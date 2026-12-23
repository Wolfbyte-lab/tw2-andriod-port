// Tier 2 host repro: real renut device/journal/present/scan-out, headless on
// lavapipe. Synthetic direct-RT at slot 26 (build 564 shape: 1280x720
// COUNT_1), cycled through both descriptor copies via real Present ->
// SubmitAndAdvance journal replay. Exit 0 = every assert held.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <vector>

#include "renut_engine/gpu/backend/video.h"

namespace {
int g_failures = 0;
void Check(bool ok, const char *what) {
  std::printf("TIER2 check %-62s %s\n", what, ok ? "OK" : "FAIL");
  if (!ok)
    ++g_failures;
}

struct Mean {
  double r = 0, g = 0, b = 0, a = 0;
  uint32_t max_rgb = 0;
};
Mean FrameMean() {
  std::vector<uint8_t> rgba;
  uint32_t w = 0, h = 0;
  Mean m;
  if (!renut::gpu::LastHeadlessFrame(rgba, w, h) || w == 0 || h == 0)
    return m;
  uint64_t sum[4] = {};
  uint64_t n = 0;
  for (uint32_t y = 0; y < h; y += 4)
    for (uint32_t x = 0; x < w; x += 4) {
      const uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
      for (int c = 0; c < 4; ++c)
        sum[c] += p[c];
      uint32_t mx = p[0] > p[1] ? p[0] : p[1];
      mx = mx > p[2] ? mx : p[2];
      if (mx > m.max_rgb)
        m.max_rgb = mx;
      ++n;
    }
  m.r = double(sum[0]) / double(n);
  m.g = double(sum[1]) / double(n);
  m.b = double(sum[2]) / double(n);
  m.a = double(sum[3]) / double(n);
  std::printf("TIER2 frame mean=%.1f,%.1f,%.1f,%.1f max_rgb=%u\n", m.r, m.g, m.b, m.a, m.max_rgb);
  return m;
}
bool Near(double v, double want) { return v > want - 8 && v < want + 8; }
}  // namespace

int main() {
  using namespace renut::gpu;
  std::printf("TIER2 start\n");
  if (!Video::CreateHostDevice()) {
    std::printf("TIER2 FAIL CreateHostDevice\n");
    return 1;
  }
  auto &s = State();
  {
    std::lock_guard lock(s.mutex);
    Check(s.headless && !s.swap_chain, "headless device, no swapchain");
    Check(s.descriptor_copies == 2, "descriptor journal copies == 2");
    Check(s.texture_sets[0] && s.texture_sets[1] && s.sampler_sets[0] && s.sampler_sets[1] &&
              s.draw_sets[0] && s.draw_sets[1],
          "both descriptor copies exist");
    Check(s.utility_layout && s.present_pipeline && s.draw_layout, "utility/present/draw layouts built");
  }

  // Synthetic direct RT: 1280x720 COUNT_1, magenta, at slot 26.
  constexpr uint32_t kW = 1280, kH = 720, kSlot = 26;
  std::unique_ptr<plume::RenderTexture> rt;
  std::unique_ptr<plume::RenderTextureView> rt_view;
  plume::RenderTextureLayout rt_layout = plume::RenderTextureLayout::UNKNOWN;
  auto fill_and_present = [&](uint8_t r, uint8_t g, uint8_t b, const char *label,
                              bool expect_journal_dirty) {
    std::vector<uint8_t> pixels(size_t(kW) * kH * 4);
    for (size_t i = 0; i < size_t(kW) * kH; ++i) {
      pixels[i * 4 + 0] = r;
      pixels[i * 4 + 1] = g;
      pixels[i * 4 + 2] = b;
      pixels[i * 4 + 3] = 255;
    }
    {
      std::lock_guard lock(s.mutex);
      if (!rt) {
        plume::RenderTextureDesc desc =
            plume::RenderTextureDesc::Texture2D(kW, kH, 1, plume::RenderFormat::R8G8B8A8_UNORM);
        desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
        rt = s.device->createTexture(desc);
        rt_view = rt ? rt->createTextureView(
                           plume::RenderTextureViewDesc::Texture2D(plume::RenderFormat::R8G8B8A8_UNORM))
                     : nullptr;
        Check(rt && rt_view, "synthetic RT + identity view created");
      }
      Check(Video::EnsureCommandListLocked(), "command list opens");
      Check(Video::UploadRGBA8Locked(rt.get(), kW, kH, pixels.data()), "RT upload recorded");
      rt_layout = plume::RenderTextureLayout::COPY_DEST;
      WriteTextureSlot(s, kSlot, rt.get(), rt_view.get());
      const uint32_t current = DescriptorCopyLocked(s);
      Check(s.texture_shadow[kSlot].texture == rt.get() &&
                s.texture_applied[current][kSlot] == s.texture_shadow[kSlot].generation,
            "slot 26 shadow+current copy written");
      // First bind journals the other copy dirty. Rewriting the identical
      // descriptor is deduped by WriteTextureSlot (generation unchanged,
      // both copies already applied) - contents change via the upload.
      Check(expect_journal_dirty
                ? s.texture_applied[current ^ 1][kSlot] != s.texture_shadow[kSlot].generation
                : s.texture_applied[current ^ 1][kSlot] == s.texture_shadow[kSlot].generation,
            expect_journal_dirty ? "slot 26 other copy journalled dirty"
                                 : "slot 26 identical rewrite deduped, copies in sync");
    }
    PresentImage image;
    image.texture = rt.get();
    image.layout = &rt_layout;
    image.descriptor = kSlot;
    image.width = kW;
    image.height = kH;
    image.source_width = kW;
    image.source_height = kH;
    image.gamma = 1.0f;
    image.primary.texture = rt.get();
    image.primary.layout = &rt_layout;
    image.primary.descriptor = kSlot;
    image.primary.format = plume::RenderFormat::R8G8B8A8_UNORM;
    image.primary.width = kW;
    image.primary.height = kH;
    image.primary.source_width = kW;
    image.primary.source_height = kH;
    image.primary.guest_va = 0x44CE2760;
    image.primary.kind = PresentTargetKind::kDirectRt;
    for (int frame = 0; frame < 4; ++frame) {
      Video::Present(&image);
      Mean m = FrameMean();
      char what[128];
      std::snprintf(what, sizeof(what), "%s frame %d scan-out colour", label, frame);
      Check(Near(m.r, r) && Near(m.g, g) && Near(m.b, b) && Near(m.a, 255), what);
    }
    {
      std::lock_guard lock(s.mutex);
      Check(s.texture_applied[0][kSlot] == s.texture_shadow[kSlot].generation &&
                s.texture_applied[1][kSlot] == s.texture_shadow[kSlot].generation,
            "slot 26 replayed into both copies");
    }
    // Frame-content measurement: A sampled / B fetch / C raw identity all
    // agree with the RT colour, canary ok (harvest lag is same-colour here).
    {
      frame_content::BlockStats stats[frame_content::kTargets][frame_content::kVariants];
      bool has_alt = true;
      uint32_t seq = 0;
      const bool have = LastFrameContentStats(stats, has_alt, seq);
      Check(have && seq != 0 && !has_alt, "frame-content sample harvested");
      for (uint32_t v = 0; v < frame_content::kVariants; ++v) {
        char what[128];
        std::snprintf(what, sizeof(what), "%s frame-content variant %u mean/canary", label, v);
        Check(stats[0][v].canary_ok && Near(stats[0][v].mean[0], r) &&
                  Near(stats[0][v].mean[1], g) && Near(stats[0][v].mean[2], b) &&
                  Near(stats[0][v].mean[3], 255) && stats[0][v].texels == uint64_t(kW) * kH,
              what);
      }
    }
  };

  fill_and_present(255, 0, 255, "magenta RT slot26", true);
  fill_and_present(0, 255, 0, "green RT slot26 rewrite", false);

  // Negative control: null descriptor slot scans out black.
  {
    PresentImage image;
    image.texture = rt.get();
    image.layout = &rt_layout;
    image.descriptor = kNullTextureSlot;
    image.width = kW;
    image.height = kH;
    image.source_width = kW;
    image.source_height = kH;
    image.gamma = 1.0f;
    Video::Present(&image);
    Mean m = FrameMean();
    Check(m.max_rgb == 0, "null slot control is black (assert can fail)");
  }
  // No image: black clear, present still advances.
  Video::Present(nullptr);
  {
    Mean m = FrameMean();
    Check(m.max_rgb == 0, "no-image present is black clear");
  }

  std::printf("TIER2 %s failures=%d\n", g_failures ? "FAIL" : "PASS", g_failures);
  std::fflush(stdout);
  // Resources are intentionally leaked at exit (video.h); skip teardown.
  std::_Exit(g_failures ? 1 : 0);
}
