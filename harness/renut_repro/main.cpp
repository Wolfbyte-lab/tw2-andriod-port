// Tier 2 host repro: real renut device/journal/present/scan-out, headless on
// lavapipe. Synthetic direct-RT at slot 26 (build 564 shape: 1280x720
// COUNT_1), cycled through both descriptor copies via real Present ->
// SubmitAndAdvance journal replay. Exit 0 = every assert held.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/guest/resources.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/render/surfaces.h"

extern "C" int setenv(const char *, const char *, int);
extern "C" int unsetenv(const char *);
extern "C" bool TW2_HostGuestMemoryInit();
extern "C" uint8_t *TW2_HostGuestBase();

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
  // Line-buffer stdout: block buffering interleaved the TIER checks with the
  // engine's stderr lines and hid how far runs 26/27 actually got (the crash
  // looked like F2 setup; census seq 1-3 showed F1-F3 had all drawn).
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  // tw2de census2: COLOR-white force is default ON in the engine. F1-F10
  // assert guest COLOR semantics (tint ratios, present-zero signature), so
  // they run under the opt-out flag; F9 below unsets it for the bypass
  // case and re-sets it for the black control. The flag is read per
  // declaration-layout build (ColorWhiteOn in BuildHostVertexLayout) and
  // every case builds a fresh declaration record, so one process can A/B
  // it. Run 28 proved the A/B itself works (log: off -> ON -> off; tint
  // present under opt-out, present-zero black under opt-out, grey under
  // ON): its 20 failures were the two harness bugs fixed below (scan-out
  // alpha, double ZYXW swizzle), not COLOR-white leaking.
  setenv("TW2_FLAG_tw2_no_color_white_txt", "1", 1);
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


  // ---- Tier 3: fabricated guest state into real DrawStateLocked ----
  // Synthetic Xenos containers (fixture spec: tier3-fixture-spec.md) ->
  // real translator/store -> real draw path -> RT readback. Fidelity:
  // synthetic shaders/state, lavapipe not Turnip, guest D3D hooks excluded.
  {
    auto check3 = [&](bool ok, const char *what) {
      std::printf("TIER3 check %-62s %s\n", what, ok ? "OK" : "FAIL");
      if (!ok) ++g_failures;
    };
    check3(TW2_HostGuestMemoryInit(), "fabricated guest memory installed");
    uint8_t *guest = TW2_HostGuestBase();
    check3(guest != nullptr, "guest arena base");
    check3(records::Init(), "record heap init over fabricated memory");
    auto put32 = [&](uint32_t va, uint32_t v) {
      guest[va] = uint8_t(v >> 24); guest[va+1] = uint8_t(v >> 16);
      guest[va+2] = uint8_t(v >> 8); guest[va+3] = uint8_t(v);
    };
    auto putf = [&](uint32_t va, float f) {
      uint32_t v; std::memcpy(&v, &f, 4); put32(va, v);
    };
    auto container = [&](const uint32_t *words, uint32_t count, uint32_t va) {
      for (uint32_t i = 0; i < count; ++i) put32(va + i * 4, words[i]);
      return guest + va;
    };
    // VS: vfetch pos->r1, uv->r2, mov oPos, mov oTexCoord0
    static const uint32_t kVs[] = {
        0x102A1101,0x00000054,0x0000003C,0,0,0,0x00000024,0,0,
        0,0x0000003C,0,0,0,0x00000020,0,0x00000002,0,0x00000001,0x00005002,0x00000050,
        0x00054001,0x00002000,0x00000000,
        0x05F81000,0x00260688,0x00000008,
        0x05F82000,0x00260688,0x00000408,
        0xC80F803E,0x00000000,0xE2010100,
        0xC80F8000,0x00000000,0xE2020200};
    static const uint32_t kPsConst[] = {
        0x102A1100,0x00000048,0x00000018,0,0,0,0x00000024,0,0,
        0,0x00000018,0,0,0,0x00000020,0,0x00000001,0x00000050,
        0x00001001,0x00002000,0x00000000,
        0xC80F8000,0x00000000,0x22000000};
    static const uint32_t kPsTex[] = {
        0x102A1100,0x00000048,0x00000024,0,0,0,0x00000024,0,0,
        0,0x00000024,0,0,0,0x00000020,0,0x00000001,0x00000050,
        0x00012001,0x00002000,0x00000000,
        0x90001001,0x0FFFF688,0x00004000,
        0xC80F8000,0x00000000,0xE2010100};
    uint32_t vs_va = 0, ps_const_va = 0, ps_tex_va = 0, decl_va = 0;
    {
      std::lock_guard lock(s.mutex);
      vs_va = CreateShaderRecordForHost(container(kVs, 36, 0x08000000), false);
      ps_const_va = CreateShaderRecordForHost(container(kPsConst, 24, 0x08001000), true);
      ps_tex_va = CreateShaderRecordForHost(container(kPsTex, 27, 0x08002000), true);
      GuestVertexElement elements[2]{};
      elements[0].Stream = 0; elements[0].Offset = 0;
      elements[0].Type = FetchDeclType(38, false, false);
      elements[0].Usage = 0; elements[0].UsageIndex = 0;  // Position0
      elements[1].Stream = 0; elements[1].Offset = 16;
      elements[1].Type = FetchDeclType(38, false, false);
      elements[1].Usage = 5; elements[1].UsageIndex = 0;  // TexCoord0
      decl_va = CreateDeclarationRecordForHost(elements, 2);
    }
    std::printf("TIER3 shader vas vs=%08X ps_const=%08X ps_tex=%08X decl=%08X\n",
                vs_va, ps_const_va, ps_tex_va, decl_va);
    check3(vs_va && ps_const_va && ps_tex_va && decl_va, "shader+declaration records created (translated)");

    // Surface object: 1280x720 COUNT_1 colour, EDRAM base 0, fmt 8_8_8_8.
    constexpr uint32_t kSurfaceVa = 0x08010000;
    put32(kSurfaceVa + 0x00, 0x100000 | 4);       // Common: created | Surface
    put32(kSurfaceVa + 0x04, 1);                  // ReferenceCount
    put32(kSurfaceVa + 0x18, 1280);               // SurfaceInfo pitch, MSAA 0
    put32(kSurfaceVa + 0x1C, 0);                  // ColorInfo base0 fmt0
    put32(kSurfaceVa + 0x20, 0);                  // HiControl
    put32(kSurfaceVa + 0x24, ((1279u) << 18) | (719u << 3));  // Size
    put32(kSurfaceVa + 0x28, 6);                  // Format (not depth)
    put32(kSurfaceVa + 0x2C, 0);                  // EdramSize

    // Texture header + data: 64x64 Fmt8_8_8_8 green, linear, clamp.
    constexpr uint32_t kTexVa = 0x08011000, kTexData = 0x08020000;
    for (uint32_t i = 0; i < 64 * 64; ++i) {
      // Guest texel word big-endian A,R,G,B? Fmt8_8_8_8 endian 0: bytes as stored.
      guest[kTexData + i * 4 + 0] = 0x00;  // B
      guest[kTexData + i * 4 + 1] = 0xFF;  // G
      guest[kTexData + i * 4 + 2] = 0x00;  // R
      guest[kTexData + i * 4 + 3] = 0xFF;  // A
    }
    put32(kTexVa + 0x00, 0x100000 | 3);
    put32(kTexVa + 0x04, 1);
    // Format fetch constant at +0x1C
    put32(kTexVa + 0x1C + 0, 2 | (2u << 10) | (2u << 13) | (2u << 16) | (2u << 22)); // type2 clamp pitch64
    put32(kTexVa + 0x1C + 4, 6 | (kTexData & ~0xFFFu));   // format6 endian0 base
    put32(kTexVa + 0x1C + 8, 63 | (63u << 13));           // 64x64
    put32(kTexVa + 0x1C + 12, (0x688u << 1) | (1u << 19) | (1u << 21) | (2u << 23)); // swizzle xyzw linear
    put32(kTexVa + 0x1C + 16, 0);
    put32(kTexVa + 0x1C + 20, 1u << 9);                   // dimension 2D

    // Vertex buffer in guest memory (stream 0 fetch path): quad pos+uv BE floats.
    constexpr uint32_t kVbVa = 0x08030000;
    const float verts[6][8] = {
        {-1,-1,0,1, 0,1,0,1}, {1,-1,0,1, 1,1,0,1}, {-1,1,0,1, 0,0,0,1},
        {-1,1,0,1, 0,0,0,1}, {1,-1,0,1, 1,1,0,1}, {1,1,0,1, 1,0,0,1}};
    for (uint32_t i = 0; i < 6; ++i)
      for (uint32_t j = 0; j < 8; ++j)
        putf(kVbVa + (i * 8 + j) * 4, verts[i][j]);

    // F4+ cases retarget these; F1-F3 keep the defaults.
    uint32_t cur_decl_va = decl_va, cur_vs_va = vs_va, cur_tex_va = kTexVa;
    uint32_t cur_vb_va = kVbVa, cur_stride = 32, cur_mask = 0xF;
    auto make_snapshot = [&](uint32_t ps_va, uint32_t blend, bool bind_texture) {
      static uint8_t snap[0x3320];
      std::memset(snap, 0, sizeof(snap));
      auto S32 = [&](uint32_t off, uint32_t v) {
        snap[off] = uint8_t(v >> 24); snap[off+1] = uint8_t(v >> 16);
        snap[off+2] = uint8_t(v >> 8); snap[off+3] = uint8_t(v);
      };
      auto SF = [&](uint32_t off, float f) { uint32_t v; std::memcpy(&v,&f,4); S32(off,v); };
      // Constants at 0x480: TextureFetch[0] copy of header fetch, VertexFetch[17] stream0
      if (bind_texture)
        for (uint32_t i = 0; i < 6; ++i) {
          uint32_t v = 0;
          const uint8_t *p = guest + cur_tex_va + 0x1C + i * 4;
          v = (uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3];
          S32(0x480 + i * 4, v);
        }
      // VertexFetch[17] at 0x480+0x270+17*8: dword0 type1? address, dword1 size/endian
      S32(0x480 + 0x270 + 17 * 8 + 0, 1 | (cur_vb_va & ~3u));
      S32(0x480 + 0x270 + 17 * 8 + 4, (6u * cur_stride) | 2u);  // size | endian 2 (BE words)
      // PS c0 = magenta opaque at 0x480+0x1300
      SF(0x480 + 0x1300 + 0, 1.0f); SF(0x480 + 0x1300 + 4, 0.0f);
      SF(0x480 + 0x1300 + 8, 1.0f); SF(0x480 + 0x1300 + 12, 1.0f);
      // Destination 0x2880
      S32(0x2880 + 0, 1280); S32(0x2880 + 4, 0);
      S32(0x2880 + 56, 0); S32(0x2880 + 60, 1279 | (719u << 16));
      // Window 0x28C0
      S32(0x28C0 + 0, 0); S32(0x28C0 + 4, 0); S32(0x28C0 + 8, 1279 | (719u << 16));
      // Values 0x28CC
      S32(0x28CC + 0, 0xFFFFFF); S32(0x28CC + 16, cur_mask);  // MaxVtxIndx, ColorMask
      SF(0x28CC + 20, 1); SF(0x28CC + 24, 1); SF(0x28CC + 28, 1); SF(0x28CC + 32, 1);
      SF(0x28CC + 56, 0.0f);  // AlphaRef
      SF(0x28CC + 60, 640); SF(0x28CC + 64, 640);
      SF(0x28CC + 68, -360); SF(0x28CC + 72, 360);
      SF(0x28CC + 76, 1); SF(0x28CC + 80, 0);
      // Control 0x2934: Depth0 Blend Color0 Hi0 Clip0 Mode0 Vte0x3F
      S32(0x2934 + 0, 0); S32(0x2934 + 4, blend); S32(0x2934 + 8, 0);
      S32(0x2934 + 24, 0x3F);
      // Bound objects
      S32(0x2FD0, cur_decl_va);
      S32(0x3210, kSurfaceVa);
      S32(0x3224, cur_vb_va);        // stream source 0 (object va; fetch const rules)
      snap[0x3268] = uint8_t(cur_stride / 4);  // stream stride /4
      if (bind_texture) S32(0x3278, cur_tex_va);
      S32(0x330C, ps_va);
      S32(0x3310, cur_vs_va);
      S32(0x331C, 0xFFFFFFFFu);      // predication none
      return snap;
    };

    auto draw_and_read = [&](uint8_t *snap, const char *label) {
      bool drew = false;
      PresentImage image;
      {
        std::lock_guard lock(s.mutex);
        const float clear[4] = {1, 0, 0, 1};  // red: no-coverage marker
        ClearStateLocked(snap, 0x1, nullptr, clear, 1.0f, 0);
        DrawCall call;
        call.primitive = 4;  // triangle list
        call.count = 6;
        drew = DrawStateLocked(snap, call);
        FlushVertexFillsLocked();
        FlushTextureFillsLocked();
        HostSurface *surface = GetHostSurfaceLocked(kSurfaceVa);
        check3(surface && surface->texture, "host surface for fabricated RT");
        if (surface && surface->texture) {
          const uint32_t slot = SurfaceSampleSlotLocked(surface);
          image.texture = surface->texture.get();
          image.layout = &surface->layout;
          image.descriptor = slot;
          image.width = surface->width;
          image.height = surface->height;
          image.source_width = surface->width;
          image.source_height = surface->height;
          image.gamma = 1.0f;
          image.primary.texture = image.texture;
          image.primary.layout = image.layout;
          image.primary.descriptor = slot;
          image.primary.format = surface->format;
          image.primary.width = surface->width;
          image.primary.height = surface->height;
          image.primary.source_width = surface->width;
          image.primary.source_height = surface->height;
          image.primary.guest_va = kSurfaceVa;
          image.primary.generation = surface->generation;
          image.primary.writes = surface->writes;
          image.primary.samples = 1;
          image.primary.kind = PresentTargetKind::kDirectRt;
        }
      }
      std::printf("TIER3 %s drew=%d\n", label, drew ? 1 : 0);
      check3(drew, label);
      // Scan-out alpha is always 255 (present PS writes alpha 1 and the
      // headless readback forces 0xFF), so it cannot carry the RT-alpha
      // asserts (238 signature, alpha-0 passthrough). Take alpha from the
      // frame-content harvest of the RT itself (primary A-sampled, the
      // same stats Tier 2 checks); RGB stays the scan-out mean, so the
      // present path is still what proves colour. Run 28 asserted the
      // scan-out alpha and failed 19 cases whose RT alpha was exactly
      // right (238 / 0.6 in the frame-content lines). A missing/stale
      // harvest leaves alpha -1 so those asserts fail loudly, not pass.
      frame_content::BlockStats before[frame_content::kTargets][frame_content::kVariants];
      bool before_alt = false;
      uint32_t seq_before = 0;
      LastFrameContentStats(before, before_alt, seq_before);
      Mean m{};
      for (int frame = 0; frame < 4; ++frame) {
        Video::Present(&image);
        m = FrameMean();
      }
      frame_content::BlockStats stats[frame_content::kTargets][frame_content::kVariants];
      bool has_alt = false;
      uint32_t seq = 0;
      const bool have = LastFrameContentStats(stats, has_alt, seq);
      m.a = have && seq > seq_before && stats[0][0].canary_ok ? stats[0][0].mean[3] : -1.0;
      std::printf("TIER3 %s scan-out mean=%.1f,%.1f,%.1f,255.0 rt_alpha=%.1f\n", label, m.r, m.g,
                  m.b, m.a);
      return m;
    };

    // F1 constant PS, opaque blend, fetch-constant stream
    {
      Mean m = draw_and_read(make_snapshot(ps_const_va, 0x00010001, false),
                             "F1 const-PS opaque fetch-stream");
      check3(Near(m.r, 255) && Near(m.g, 0) && Near(m.b, 255), "F1 RT magenta (not red clear, not black)");
    }
    // F2 textured PS, SrcAlpha blend (menu blend 07010706), green texture
    {
      Mean m = draw_and_read(make_snapshot(ps_tex_va, 0x07010706, true),
                             "F2 tex-PS SrcAlpha");
      check3(m.g > 200 && m.r < 60, "F2 RT green-dominant");
    }
    // F3 textured PS, no texture bound: descriptor-black control
    {
      Mean m = draw_and_read(make_snapshot(ps_tex_va, 0x00010001, false),
                             "F3 tex-PS unbound control");
      check3(m.r < 60 && m.g < 60 && m.b < 60, "F3 RT black (assert can fail)");
    }

    // ---- F4-F8: build 565 alpha-but-no-RGB signature ----
    // VS exports oColor0 (GLSL location 16; export register 1, matching the
    // container's interpolator reg field) from a COLOR fetch; PS multiplies
    // texel by iColor0. Containers extend the F1-F3 shapes: CF sequence bit
    // per instruction (1=fetch, 0=alu, LSB first), element address = fetch
    // instruction index, VS interpolator reg = export register, PS
    // interpolator reg = the r register holding it. Interpolator word:
    // usageIndex bits 0-3, usage bits 4-7, reg bits 8-11, so oColor0 on
    // export register 1 is 0x000001A0. (Runs 26/27 carried 0x000010A0: reg
    // field 0, duplicating oTexCoord0's register, so the translator's
    // interpolator map held no register 1 and the oColor0 export crashed it.)
    static const uint32_t kVsColor[] = {
        0x102A1101,0x0000005C,0x00000054,0,0,0,0x00000024,0,0,
        0,0x00000054,0,0,0,0x00000040,0,0x00000003,0,
        0x00000001,0x00005002,0x0000A003,0x00000050,0x000001A0,
        0x00156001,0x00002000,0x00000000,
        0x05F81000,0x00260688,0x00000008,
        0x05F82000,0x00260688,0x00000408,
        // COLOR fetch dst swizzle XYZW (dword1 low bits 0x688, as pos/uv):
        // the declaration type carries the element swizzle in this engine
        // (vertex_format conversion; GuestBound copies the bound fetch's
        // dst swizzle into the decl type), and the translator also applies
        // the microcode dst swizzle in the VS body. Run 28 used ZYXW here
        // (0x0006060A) on top of the ZYXW D3DCOLOR decl, swapping R/B a
        // second time: tint scanned out 61,118,237 instead of 238,118,60
        // while the census conv_mean was already correct (1,.502,.251).
        0x05F83000,0x00060688,0x00000203,
        0xC80F803E,0x00000000,0xE2010100,
        0xC80F8000,0x00000000,0xE2020200,
        0xC80F8001,0x00000000,0xE2030300};  // mov oColor0 (export reg 1), r3
    static const uint32_t kPsTexColor[] = {
        0x102A1100,0x0000004C,0x00000024,0,0,0,0x00000024,0,0,
        0,0x00000024,0,0,0,0x00000040,0,0x00000001,
        0x00000050,0x000002A0,
        0x00012001,0x00002000,0x00000000,
        0x90001001,0x0FFFF688,0x00004000,
        0xC80F8000,0x00000000,0xE1010200};  // oC0 = r1(tex) * r2(iColor0)
    uint32_t vs_color_va = 0, ps_texcolor_va = 0;
    {
      std::lock_guard lock(s.mutex);
      vs_color_va = CreateShaderRecordForHost(container(kVsColor, 44, 0x08004000), false);
      ps_texcolor_va = CreateShaderRecordForHost(container(kPsTexColor, 28, 0x08005000), true);
    }
    std::printf("TIER3 color shader vas vs=%08X ps=%08X\n", vs_color_va, ps_texcolor_va);
    check3(vs_color_va && ps_texcolor_va, "COLOR VS/PS records created (translated)");

    // BC3 alpha-mask textures: alpha half endpoints 238, colour half zero.
    auto make_bc3 = [&](uint32_t va, uint32_t data_va, uint32_t w, uint32_t h) {
      const uint32_t blocks = (w / 4) * (h / 4);
      for (uint32_t i = 0; i < blocks; ++i) {
        uint8_t *blk = guest + data_va + i * 16;
        std::memset(blk, 0, 16);
        blk[0] = 238; blk[1] = 238;  // alpha endpoints, indices 0
      }
      put32(va + 0x00, 0x100000 | 3);
      put32(va + 0x04, 1);
      put32(va + 0x1C + 0, 2 | (2u << 10) | (2u << 13) | (2u << 16) | ((w / 32) << 22));
      put32(va + 0x1C + 4, 20 | (data_va & ~0xFFFu));  // BC3, endian 0, linear
      put32(va + 0x1C + 8, (w - 1) | ((h - 1) << 13));
      put32(va + 0x1C + 12, (0x688u << 1) | (1u << 19) | (1u << 21) | (2u << 23));
      put32(va + 0x1C + 16, 0);
      put32(va + 0x1C + 20, 1u << 9);
      return va;
    };
    const uint32_t kBc3SmallVa = make_bc3(0x08012000, 0x08040000, 64, 64);
    const uint32_t kBc3LargeVa = make_bc3(0x08013000, 0x08200000, 1024, 1024);  // 1 MiB blocks

    // Vertex layouts: 24 = pos3+uv2+color, 20 = pos2+uv2+color,
    // 12 = pos2+color, 20m = pos3+uv2 (no COLOR element).
    auto make_vb = [&](uint32_t va, uint32_t stride, int layout, uint32_t color_word) {
      const float pos[6][2] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};
      const float uv[6][2] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};
      for (uint32_t i = 0; i < 6; ++i) {
        const uint32_t base = va + i * stride;
        putf(base + 0, pos[i][0]); putf(base + 4, pos[i][1]);
        if (layout == 24 || layout == 20) {  // 20m: pos3+uv2, stride 20
          if (layout == 24 || stride == 20) putf(base + 8, 0.0f);
        }
        if (stride == 24) {
          putf(base + 12, uv[i][0]); putf(base + 16, uv[i][1]);
          put32(base + 20, color_word);
        } else if (stride == 20 && layout == 20) {
          putf(base + 8, uv[i][0]); putf(base + 12, uv[i][1]);
          put32(base + 16, color_word);
        } else if (stride == 20) {  // missing-COLOR layout
          putf(base + 12, uv[i][0]); putf(base + 16, uv[i][1]);
        } else {  // stride 12
          put32(base + 8, color_word);
        }
      }
      return va;
    };
    auto make_decl = [&](uint32_t color_type, int layout) {
      GuestVertexElement elements[3]{};
      uint32_t n = 0;
      auto add = [&](uint32_t offset, uint32_t type, uint8_t usage) {
        elements[n].Stream = 0; elements[n].Offset = uint16_t(offset);
        elements[n].Type = type; elements[n].Usage = usage; elements[n].UsageIndex = 0;
        ++n;
      };
      if (layout == 24) {
        add(0, FetchDeclType(57, false, false), 0);
        add(12, FetchDeclType(37, false, false), 5);
        add(20, color_type, 10);
      } else if (layout == 20) {
        add(0, FetchDeclType(37, false, false), 0);
        add(8, FetchDeclType(37, false, false), 5);
        add(16, color_type, 10);
      } else if (layout == 12) {
        add(0, FetchDeclType(37, false, false), 0);
        add(8, color_type, 10);
      } else {  // missing COLOR
        add(0, FetchDeclType(57, false, false), 0);
        add(12, FetchDeclType(37, false, false), 5);
      }
      std::lock_guard lock(s.mutex);
      return CreateDeclarationRecordForHost(elements, n);
    };
    const uint32_t kD3dColorType = 0x182886;  // fmt6, endian2, swizzle ZYXW
    const uint32_t kTintWord = 0xFFFF8040;    // A255 R255 G128 B64
    auto run_case = [&](const char *label, uint32_t decl, uint32_t vb, uint32_t stride,
                        uint32_t tex_va, uint32_t blend) {
      cur_decl_va = decl; cur_vs_va = vs_color_va; cur_tex_va = tex_va;
      cur_vb_va = vb; cur_stride = stride;
      Mean m = draw_and_read(make_snapshot(ps_texcolor_va, blend, true), label);
      std::printf("TIER3 %s mean=%.1f,%.1f,%.1f,%.1f max_rgb=%u\n", label, m.r, m.g, m.b, m.a,
                  m.max_rgb);
      return m;
    };
    // Tint (255,128,64) x AAAA grey (238): scan-out ~238,118,60 (the +1.4
    // red is the uncovered clear edge), RT alpha 238. Ratios separate
    // tint from white/grey (g/r ~0.50, b/r ~0.25 vs ~1) and from black.
    auto tint_ok = [&](const Mean &m) {
      return m.r > 150 && m.g > 0.35 * m.r && m.g < 0.65 * m.r && m.b > 0.1 * m.r &&
             m.b < 0.4 * m.r && Near(m.a, 238);
    };

    // F4 COLOR tint x AAAA atlas, guest strides 24/20/12 (565 patterns).
    {
      Mean m = run_case("F4 stride24 D3DCOLOR x BC3-AAAA", make_decl(kD3dColorType, 24),
                        make_vb(0x08031000, 24, 24, kTintWord), 24, kBc3SmallVa, 0x07010706);
      check3(tint_ok(m), "F4 stride24 tint ratios + alpha 238");
    }
    {
      Mean m = run_case("F4 stride20 D3DCOLOR x BC3-AAAA", make_decl(kD3dColorType, 20),
                        make_vb(0x08032000, 20, 20, kTintWord), 20, kBc3SmallVa, 0x07010706);
      check3(tint_ok(m), "F4 stride20 tint ratios + alpha 238");
    }
    {
      Mean m = run_case("F4 stride12 D3DCOLOR x BC3-AAAA", make_decl(kD3dColorType, 12),
                        make_vb(0x08033000, 12, 12, kTintWord), 12, kBc3SmallVa, 0x07010706);
      check3(tint_ok(m), "F4 stride12 tint ratios + alpha 238");
    }
    // F6 missing COLOR reads white; present-zero 10_11_11 is the 565 signature.
    {
      Mean m = run_case("F6 missing COLOR x BC3-AAAA", make_decl(0, 0),
                        make_vb(0x08034000, 20, 0, 0), 20, kBc3SmallVa, 0x07010706);
      check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r) && Near(m.a, 238),
             "F6 missing COLOR = white tint (grey atlas)");
    }
    {
      Mean m = run_case("F6 present-zero 10_11_11 x BC3-AAAA",
                        make_decl(FetchDeclType(16, false, false), 24),
                        make_vb(0x08035000, 24, 24, 0), 24, kBc3SmallVa, 0x07010706);
      check3(m.r < 10 && m.g < 10 && m.b < 10 && Near(m.a, 238),
             "F6 present-zero COLOR reproduces RGB0/alpha238 signature (control)");
    }
    // F5 COLOR formats.
    {
      const uint32_t word = 1023 | (512u << 10) | (256u << 20) | (3u << 30);
      Mean m = run_case("F5 2_10_10_10 unsigned x BC3-AAAA",
                        make_decl(FetchDeclType(7, false, false), 24),
                        make_vb(0x08036000, 24, 24, word), 24, kBc3SmallVa, 0x07010706);
      check3(tint_ok(m), "F5 2_10_10_10 unsigned tint ratios");
    }
    {
      const uint32_t word = 2047 | (1024u << 11) | (256u << 22);
      Mean m = run_case("F5 10_11_11 x BC3-AAAA", make_decl(FetchDeclType(16, false, false), 24),
                        make_vb(0x08037000, 24, 24, word), 24, kBc3SmallVa, 0x07010706);
      check3(tint_ok(m), "F5 10_11_11 tint ratios, W defaults 1");
    }
    {
      Mean m = run_case("F5 D3DCOLOR native-swizzle decl x BC3-AAAA",
                        make_decl(FetchDeclType(6, false, false), 24),
                        make_vb(0x08038000, 24, 24, kTintWord), 24, kBc3SmallVa, 0x07010706);
      check3(m.b > 150 && m.g > 0.35 * m.b && m.r > 0.1 * m.b && m.r < 0.4 * m.b,
             "F5 native swizzle rotates channels (B>G>R), does not zero RGB");
    }
    // F8 large BC3 alpha mask (>256 KiB of blocks): probe cap convict/fix.
    {
      Mean m = run_case("F8 large BC3 1024x1024 mask x white COLOR",
                        make_decl(kD3dColorType, 24),
                        make_vb(0x08039000, 24, 24, 0xFFFFFFFF), 24, kBc3LargeVa, 0x07010706);
      check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r) && Near(m.a, 238),
             "F8 large BC3 mask gets AAAA (grey, not RGB0/alpha238)");
    }
    // F7 SrcAlpha-family blends, COLOR alpha 0: force-opaque must passthrough
    // RGB (grey) instead of guest-blending over the red clear.
    for (uint32_t blend : {0x07010706u, 0x00010706u, 0x01010706u, 0x06010706u}) {
      char label[64];
      std::snprintf(label, sizeof(label), "F7 blend %08X alpha0 COLOR", blend);
      Mean m = run_case(label, make_decl(kD3dColorType, 24),
                        make_vb(0x0803A000, 24, 24, 0x00FFFFFF), 24, kBc3SmallVa, blend);
      char what[80];
      std::snprintf(what, sizeof(what), "F7 blend %08X force-opaque passthrough", blend);
      check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r) && m.a < 10, what);
    }
    // F7 non-family control: colour One/One additive is intentionally NOT
    // rewritten (glow/accumulation semantics): grey + red clear = R255,
    // G/B grey. (07010701 One/InvSrcAlpha premultiplied joined the family
    // in census2 and is asserted in F10.)
    {
      Mean m = run_case("F7 blend 01010101 additive control", make_decl(kD3dColorType, 24),
                        make_vb(0x0803B000, 24, 24, 0x00FFFFFF), 24, kBc3SmallVa, 0x01010101);
      check3(m.r > 240 && m.g > 150 && Near(m.b, m.g), "F7 additive blend keeps guest semantics");
    }

    // ---- F9: COLOR-white force (census2 suspect 1 bypass) ----
    // Present-zero COLOR + AAAA atlas: black under the opt-out (F6
    // control), colour with the force ON (default), black again when the
    // opt-out returns. Each case builds a fresh declaration so the layout
    // is rebuilt under the flag state being tested.
    {
      unsetenv("TW2_FLAG_tw2_no_color_white_txt");
      Mean m = run_case("F9 present-zero COLOR, color-white ON",
                        make_decl(FetchDeclType(16, false, false), 24),
                        make_vb(0x0803C000, 24, 24, 0), 24, kBc3SmallVa, 0x07010706);
      check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r) && Near(m.a, 238),
             "F9 color-white bypass: present-zero COLOR + atlas = colour");
      // Tint is also bypassed (white), proving COLOR is not read at all.
      Mean t = run_case("F9 tint COLOR, color-white ON", make_decl(kD3dColorType, 24),
                        make_vb(0x0803C800, 24, 24, kTintWord), 24, kBc3SmallVa, 0x07010706);
      check3(t.r > 150 && Near(t.g, t.r) && Near(t.b, t.r),
             "F9 color-white bypass: tint replaced by white");
      setenv("TW2_FLAG_tw2_no_color_white_txt", "1", 1);
      Mean c = run_case("F9 present-zero COLOR, opt-out control",
                        make_decl(FetchDeclType(16, false, false), 24),
                        make_vb(0x0803D000, 24, 24, 0), 24, kBc3SmallVa, 0x07010706);
      check3(c.r < 10 && c.g < 10 && c.b < 10 && Near(c.a, 238),
             "F9 opt-out control: present-zero COLOR black again (assert can fail)");
    }

    // ---- F10: force-opaque full blend/mask family escapes ----
    // COLOR alpha 0 (white RGB) x AAAA atlas over the red clear: every
    // escape state must passthrough the grey PS colour (~238,237,237),
    // not guest-blend it away. RT alpha written is the PS alpha verbatim
    // (0, mean ~0.6 from the clear edge; scan-out alpha is always 255).
    for (uint32_t blend : {0x07010701u,   // premultiplied One/InvSrcAlpha
                           0x07010106u,   // SrcAlpha/One additive
                           0x01000100u,   // ZERO/ONE (dst kept)
                           0x07010007u,   // InvSrcAlpha/Zero
                           0x0701070Cu}) {  // blend-factor source
      char label[72];
      std::snprintf(label, sizeof(label), "F10 blend %08X escape", blend);
      Mean m = run_case(label, make_decl(kD3dColorType, 24),
                        make_vb(0x0803E000, 24, 24, 0x00FFFFFF), 24, kBc3SmallVa, blend);
      char what[88];
      std::snprintf(what, sizeof(what), "F10 blend %08X force-opaque passthrough", blend);
      check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r) && m.a < 10, what);
    }
    // Mask escapes: 0x8 (alpha only) and 0x1 (red only) must write full RGB.
    for (uint32_t mask : {0x8u, 0x1u, 0x0u}) {
      cur_mask = mask;
      char label[72];
      std::snprintf(label, sizeof(label), "F10 mask %X escape", mask);
      Mean m = run_case(label, make_decl(kD3dColorType, 24),
                        make_vb(0x0803E800, 24, 24, 0xFFFFFFFF), 24, kBc3SmallVa, 0x00010001);
      char what[88];
      std::snprintf(what, sizeof(what), "F10 mask %X forced to full RGB write", mask);
      check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r), what);
    }
    cur_mask = 0xF;

    // ---- F11: census2 phase/blend logic unit checks ----
    {
      check3(Census2PhaseForFrame(800, 0) == 1 && Census2PhaseForFrame(1400, 0) == 2 &&
                 Census2PhaseForFrame(3000, 0) == 3 && Census2PhaseForFrame(801, 0) == -1,
             "F11 census2 fixed phases 800/1400/3000");
      check3(Census2PhaseForFrame(120, 120) == 0 && Census2PhaseForFrame(121, 120) == 0 &&
                 Census2PhaseForFrame(122, 120) == -1,
             "F11 census2 first-1280 phase covers detection + next frame");
      check3(Census2PhaseForFrame(800, 800) == 1 && Census2PhaseForFrame(801, 800) == -1,
             "F11 census2 first-1280 on a fixed phase does not double-count");
      const Census2Blend premul = Census2ForceOpaque(0x07010701, 0xF, true);
      const Census2Blend additive = Census2ForceOpaque(0x01010101, 0xF, true);
      const Census2Blend mask8 = Census2ForceOpaque(0x00010001, 0x8, true);
      const Census2Blend no_ps = Census2ForceOpaque(0x07010706, 0x8, false);
      const Census2Blend mask7 = Census2ForceOpaque(0x00010001, 0x7, true);
      check3(premul.rewritten && premul.blend == 0x00010001u, "F11 premultiplied rewritten");
      check3(!additive.rewritten, "F11 One/One additive intentionally kept");
      check3(mask8.rewritten && mask8.mask == 0xFu && mask8.blend == 0x00010001u,
             "F11 mask 0x8 forced, passthrough blend untouched");
      check3(!no_ps.rewritten, "F11 no-PS draw intentionally kept");
      check3(!mask7.rewritten, "F11 mask 0x7 (alpha-only missing) intentionally kept");
      check3(kCensus2QuotaPerPhase * 4 + kCensus2EscapeCap + kCensus2PsDumpCap * 6 <= 150,
             "F11 census2 line budget <= 150");
    }
  }

  std::printf("TIER2 %s failures=%d\n", g_failures ? "FAIL" : "PASS", g_failures);
  std::fflush(stdout);
  // Resources are intentionally leaked at exit (video.h); skip teardown.
  std::_Exit(g_failures ? 1 : 0);
}
