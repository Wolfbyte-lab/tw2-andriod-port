// Tier 2 host repro: real renut device/journal/present/scan-out, headless on
// lavapipe. Synthetic direct-RT at slot 26 (build 564 shape: 1280x720
// COUNT_1), cycled through both descriptor copies via real Present ->
// SubmitAndAdvance journal replay. Exit 0 = every assert held.
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/guest/resources.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"
#include "clean_picture_path.h"
#include "src/tw2_clear_load.h"
#include "src/tw2_lean_barrier.h"
#include "src/tw2_gpu_untile.h"
#include "src/tw2_audio_clock.h"
#include "src/tw2_flag_cache.h"
#include "src/tw2_perf_round2.h"
#include "src/tw2_present_snapshot.h"
#include "src/tw2_real_fix.h"

extern "C" int setenv(const char *, const char *, int);
extern "C" int unsetenv(const char *);
extern "C" void Tw2ClearLoadCounters(uint64_t *out);
extern "C" void Tw2LeanBarrierCounters(uint64_t *out);
extern "C" void Tw2GpuUntileCounters(uint64_t *out);
extern "C" bool TW2_HostGuestMemoryInit();
extern "C" uint8_t *TW2_HostGuestBase();

// F20 movie gate seams: strong definitions override the weak port
// symbols in textures.cpp. Seq 0 / mode 0 (absent) until F20, so
// earlier fixtures see the same no-movie harness as before.
// F29 clean UI layer producer seam: strong definitions override the
// weak port symbols in present.cpp (same shape as the movie hand-off).
// Seq 0 = no layer; the engine must then present the base untouched.
uint64_t g_f29_seq = 0;
uint32_t g_f29_fills = 0;
extern "C" uint64_t TW2_CleanUiLayerSeq() { return g_f29_seq; }
extern "C" bool TW2_CleanUiLayerBgra(uint8_t *dst, uint32_t pitch_texels,
                                     uint32_t w, uint32_t h, uint64_t *seq) {
  ++g_f29_fills;
  if (g_f29_seq == 0 || dst == nullptr || w != 1280 || h != 720)
    return false;
  // BGRA straight alpha: left quarter opaque UI colour (255,128,64),
  // second quarter white at alpha 128, right half transparent.
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) {
      uint8_t *px = dst + (size_t(y) * pitch_texels + x) * 4;
      if (x < w / 4) { px[0]=64; px[1]=128; px[2]=255; px[3]=255; }
      else if (x < w / 2) { px[0]=255; px[1]=255; px[2]=255; px[3]=128; }
      else { px[0]=px[1]=px[2]=px[3]=0; }
    }
  if (seq) *seq = g_f29_seq;
  return true;
}
uint64_t g_f20_seq = 0;
int g_f20_fill_mode = 0;
uint32_t g_f20_fill_calls = 0;
extern "C" uint64_t TW2_UsmPictureSeq() { return g_f20_seq; }
extern "C" bool TW2_UsmFillSurface(uint32_t, uint8_t *dst, uint32_t pitch, uint32_t height,
                                   bool, uint32_t) {
  ++g_f20_fill_calls;
  if (g_f20_fill_mode == 0 || dst == nullptr)
    return false;
  if (g_f20_fill_mode == 2) {  // census pattern raw FF00FF00
    for (uint64_t i = 0; i < uint64_t(pitch) * height * 4u; i += 4) {
      dst[i] = 0xFF; dst[i + 1] = 0x00; dst[i + 2] = 0xFF; dst[i + 3] = 0x00;
    }
    return true;
  }
  if (g_f20_fill_mode == 3) {  // zero picture
    std::memset(dst, 0, size_t(pitch) * height * 4u);
    return true;
  }
  // Mode 1: known colour R200 G100 B50, fill bytes [FF,B,G,R] at the
  // Xenos tiled offset (same formula as F17 / the device fill).
  auto tiled_off = [](uint32_t x, uint32_t y, uint32_t p) {
    auto align_mask = [](uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); };
    const uint32_t tiles_per_row = align_mask(p, 32) >> 5;
    const uint32_t shift = 2 + 6;
    const uint32_t tile = (((x >> 5) + (y >> 5) * tiles_per_row) << shift) & 0x1FFFFFFFu;
    const uint32_t micro = (((x & 7) + ((y << 2) & 0x18)) << shift) >> 6;
    const uint32_t a = 2 * (tile + (micro & ~0xFu)) + (micro & 0xF) +
                       (((y >> 3) & 1) << shift) + ((y & 1) << 4);
    const uint32_t b = ((2 * ((x >> 3) + ((y >> 2) & 2))) & 6) + ((y >> 4) & 1);
    return ((b & 1) << 11) + (((a >> 6) & 7) << 8) + ((b & ~1u) << 5) +
           ((a & ~0x1FFu) << 3) + (a & 0x3F);
  };
  for (uint32_t y = 0; y < height; ++y)
    for (uint32_t x = 0; x < pitch; ++x) {
      uint8_t *t = dst + tiled_off(x, y, pitch);
      t[0] = 0xFF; t[1] = 50; t[2] = 100; t[3] = 200;
    }
  return true;
}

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
  unsetenv("TW2_FLAG_tw2_color_white_txt");  // guest COLOR (default)
  setenv("TW2_FLAG_tw2_alpha_mask_rgb_txt", "1", 1);  // AAAA opt-in: F1-F30 atlas legs
  // F31 (build 571 picture): force-opaque is no longer the shipped
  // default (guest SrcAlpha 07010706 was rewritten to passthrough
  // 00010001, painting transparent texels as white blocks / the logo
  // square). F1-F30 were written under the bypass, so they run under
  // the tw2-force-opaque.txt opt-in; F31 unsets it for the shipped
  // default leg and restores it after. The engine reads the flag per
  // draw (like tw2-no-vte-ndc), so one process can A/B it.
  setenv("TW2_FLAG_tw2_force_opaque_txt", "1", 1);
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
    uint32_t cur_surface_va = kSurfaceVa;
    float cur_ps_const[4] = {1.0f, 0.0f, 1.0f, 1.0f};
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
      // PS c0 at 0x480+0x1300 (magenta opaque unless a case retargets it)
      for (int i = 0; i < 4; ++i) SF(0x480 + 0x1300 + i * 4, cur_ps_const[i]);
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
      S32(0x3210, cur_surface_va);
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
        HostSurface *surface = GetHostSurfaceLocked(cur_surface_va);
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
          image.primary.guest_va = cur_surface_va;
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
      setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);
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
      unsetenv("TW2_FLAG_tw2_color_white_txt");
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

    // ---- F31: guest alpha blend is the shipped default (build 571) ----
    // Device 571 shows a real picture but white blocks / a white logo
    // square: census blend_raw 07010706 (SrcAlpha/InvSrcAlpha) was
    // rewritten by force-opaque to eff 00010001 (One/Zero), so texels
    // with alpha ~0 and white RGB overwrite the background instead of
    // blending away. Shipped default must keep guest blend: alpha-0
    // COLOR x AAAA atlas over the red clear leaves the clear (red
    // dominant, G/B ~0); half-alpha blends halfway; the
    // tw2-force-opaque.txt opt-in reproduces the 571 passthrough
    // (grey) as the same-APK A/B. COLOR-white and AAAA escapes are
    // likewise default OFF with opt-ins, asserted below.
    {
      unsetenv("TW2_FLAG_tw2_force_opaque_txt");  // shipped default
      Mean m = run_case("F31 blend 07010706 alpha0 COLOR default",
                        make_decl(kD3dColorType, 24),
                        make_vb(0x0803F800, 24, 24, 0x00FFFFFF), 24, kBc3SmallVa,
                        0x07010706);
      check3(m.r > 200 && m.g < 40 && m.b < 40,
             "F31 default guest SrcAlpha: alpha0 texel leaves background (no white square)");
      Mean h = run_case("F31 blend 07010706 half-alpha COLOR default",
                        make_decl(kD3dColorType, 24),
                        make_vb(0x0803F800, 24, 24, 0x80FFFFFF), 24, kBc3SmallVa,
                        0x07010706);
      check3(h.g > 60 && h.g < 170 && Near(h.b, h.g) && h.r > h.g,
             "F31 default guest SrcAlpha: half-alpha blends halfway");
      setenv("TW2_FLAG_tw2_force_opaque_txt", "1", 1);  // opt-in A/B
      Mean o = run_case("F31 blend 07010706 alpha0 COLOR opt-in",
                        make_decl(kD3dColorType, 24),
                        make_vb(0x0803F800, 24, 24, 0x00FFFFFF), 24, kBc3SmallVa,
                        0x07010706);
      check3(o.r > 150 && Near(o.g, o.r) && Near(o.b, o.r) && o.a < 10,
             "F31 tw2-force-opaque opt-in reproduces 571 passthrough");
      // COLOR-white escape also default OFF: present-zero COLOR is
      // honoured (black) by default, white only under its opt-in.
      Mean cw = run_case("F31 present-zero COLOR default",
                         make_decl(FetchDeclType(16, false, false), 24),
                         make_vb(0x0803F800, 24, 24, 0), 24, kBc3SmallVa, 0x07010706);
      check3(cw.r < 10 && cw.g < 10 && cw.b < 10,
             "F31 default guest COLOR honoured (no color-white force)");
      setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);
      Mean cwo = run_case("F31 present-zero COLOR opt-in",
                          make_decl(FetchDeclType(16, false, false), 24),
                          make_vb(0x0803F800, 24, 24, 0), 24, kBc3SmallVa, 0x07010706);
      check3(cwo.r > 150 && Near(cwo.g, cwo.r),  // RGB only: fc seq cap spent
             "F31 tw2-color-white opt-in reproduces white COLOR");
      unsetenv("TW2_FLAG_tw2_color_white_txt");
      // AAAA alpha-mask escape also default OFF: identity sampling of
      // the mask atlas (RGB 0, alpha 238) by default, grey only under
      // its opt-in (restored after for F12+ atlas legs).
      unsetenv("TW2_FLAG_tw2_alpha_mask_rgb_txt");
      // Fresh atlas VA: the per-frame bind memo would otherwise serve
      // the AAAA binding cached under the opt-in for kBc3SmallVa.
      const uint32_t kBc3FreshVa = make_bc3(0x08015000, 0x08043000, 64, 64);
      Mean am = run_case("F31 mask atlas identity default",
                         make_decl(kD3dColorType, 24),
                         make_vb(0x0803F800, 24, 24, 0xFFFFFFFF), 24, kBc3FreshVa,
                         0x07010706);
      check3(am.r < 10 && am.g < 10 && am.b < 10,  // RGB only: fc seq cap spent
             "F31 default identity swizzle (no AAAA rewrite)");
      setenv("TW2_FLAG_tw2_alpha_mask_rgb_txt", "1", 1);
      const uint32_t kBc3Fresh2Va = make_bc3(0x08017000, 0x08044000, 64, 64);
      Mean amo = run_case("F31 mask atlas AAAA opt-in", make_decl(kD3dColorType, 24),
                          make_vb(0x0803F800, 24, 24, 0xFFFFFFFF), 24, kBc3Fresh2Va,
                          0x07010706);
      check3(amo.r > 150 && Near(amo.g, amo.r),  // RGB only: fc seq cap spent
             "F31 tw2-alpha-mask-rgb opt-in reproduces AAAA grey");
      // Force-opaque + AAAA opt-ins stay set: F12+ fixtures were
      // written under the bypasses.
    }

    // ---- F32: flag-file TTL cache (loading-stall fix) ----
    // Device TW2_FlagFilePresent stat()ed two FUSE paths per call,
    // uncached, under a global mutex, and the renderer calls it per
    // draw/clear/resolve/present (~100 FUSE stats/frame at menu shape,
    // scaling with scene draw count). The shipped cache
    // (src/tw2_flag_cache.h, used by tw2_graphics_selftest.cpp) must:
    // probe once, serve repeats inside the TTL even if the file
    // appears, re-probe after expiry (same-APK A/B within 1 s), and
    // keep names independent. Fake clock + counting probe: exact.
    {
      tw2_flag_cache::Cache cache;
      uint64_t probes = 0;
      bool on_disk = false;
      auto probe = [&] { return on_disk; };
      check3(!cache.Get("tw2-x.txt", 0, probe, &probes) && probes == 1,
             "F32 first read probes once, absent");
      on_disk = true;  // file added mid-run
      bool storm_ok = true;
      for (int i = 0; i < 10000; ++i)
        storm_ok = storm_ok && !cache.Get("tw2-x.txt", 999, probe, &probes);
      check3(storm_ok && probes == 1,
             "F32 10000 reads inside TTL: cached, zero extra probes");
      check3(cache.Get("tw2-x.txt", 1000, probe, &probes) && probes == 2,
             "F32 expiry re-probes: A/B file seen within 1 s");
      on_disk = false;
      check3(cache.Get("tw2-x.txt", 1999, probe, &probes) && probes == 2,
             "F32 removal also waits for TTL, still cached present");
      check3(!cache.Get("tw2-x.txt", 2000, probe, &probes) && probes == 3,
             "F32 removal seen at next expiry");
      check3(!cache.Get("tw2-y.txt", 2000, probe, &probes) && probes == 4 &&
                 cache.size() == 2,
             "F32 distinct flag names probe independently");
    }

    // ---- F34: virtual audio clock + movie-stall decision (572) ----
    // 572: audio-off refused registration, mixer never pumped, intro
    // demuxed '@SFA' ~3300/s for 63 s with SFV/pictures frozen; the
    // movie tick then stopped during loading so the tick-only finish
    // hack could never fire for prolog_loop. Pure logic in
    // src/tw2_audio_clock.h, used by renut_host_glue.cpp (mode) and
    // tw2de_usm_ffmpeg.cpp (stall, tick + vblank watchdog).
    {
      using namespace tw2_audio_clock;
      check3(DecideMode(true, false, false) == Mode::kVirtualClock,
             "F34 audio-off still gets virtual clock (silent, pumped)");
      check3(DecideMode(false, false, false) == Mode::kVirtualClock,
             "F34 default gets virtual clock");
      check3(DecideMode(false, true, false) == Mode::kVirtualClock,
             "F34 audio-on gets virtual clock (no output device)");
      check3(DecideMode(true, false, true) == Mode::kRefuse,
             "F34 tw2-audio-no-virtual restores old refusal");
      StallInput intro{0, 63000, 63000, 63000, 0, false, 0};
      check3(DecideStall(intro) == StallAction::kFinishCri,
             "F34 intro 572 shape (0 pictures, SFV frozen) finishes");
      StallInput intro_early{0, 7000, 7000, 7000, 0, false, 0};
      check3(DecideStall(intro_early) == StallAction::kNone,
             "F34 movie under 8 s left alone");
      StallInput menu{180, 60000, 100, 100, 0, false, 0};
      check3(DecideStall(menu) == StallAction::kNone,
             "F34 menu loop still producing pictures left alone");
      StallInput prolog{33, 20000, 9000, 9000, 0, false, 0};
      check3(DecideStall(prolog) == StallAction::kFinishCri,
             "F34 prolog_loop produced then stopped: finishes");
      StallInput starved{0, 20000, 9000, 100, 0, false, 0};
      check3(DecideStall(starved) == StallAction::kNone,
             "F34 SFV still flowing, no picture yet: left alone");
      StallInput s1_noop{0, 20000, 20000, 20000, 1, false, 0};
      check3(DecideStall(s1_noop) == StallAction::kFinishPlayer,
             "F34 stage1 wrote nothing (572): escalate immediately");
      StallInput s1_wrote{0, 20000, 20000, 20000, 1, true, 1000};
      check3(DecideStall(s1_wrote) == StallAction::kNone,
             "F34 stage1 wrote: grace period before escalation");
      s1_wrote.stage_age_ms = 5000;
      check3(DecideStall(s1_wrote) == StallAction::kFinishPlayer,
             "F34 stage1 wrote, still status 5 after 5 s: escalate");
      StallInput done{0, 99999, 99999, 99999, 2, false, 99999};
      check3(DecideStall(done) == StallAction::kNone,
             "F34 stage2 done: never repeats");
    }

    // ---- F35: present snapshot double-buffer + discriminator (572 flicker) ----
    // 572 scanned the live COUNT_1 direct RT out; the guest clears/redraws
    // that same texture next frame, so ordering slack flickers picture/
    // black. The snapshot copies the completed RT into alternating staging
    // buffers at Swap. Pure logic (src/tw2_present_snapshot.h) must
    // alternate buffers, count identity changes and zero writes-delta
    // (guest-alternating) presents; the staging targets themselves must be
    // two distinct identities, stable per buffer, and scan out.
    {
      tw2_present_snapshot::Tracker tr;
      auto o1 = tr.Observe(0x44CE2760, 12, 100);
      auto o2 = tr.Observe(0x44CE2760, 12, 130);
      auto o3 = tr.Observe(0x44CE2760, 12, 130);  // guest swapped, no redraw
      auto o4 = tr.Observe(0x44CE2690, 12, 7);    // guest alternated RT
      check3(o1.buffer == 0 && o2.buffer == 1 && o3.buffer == 0 && o4.buffer == 1,
             "F35 staging buffer alternates every present");
      check3(o1.identity_changed && !o2.identity_changed && !o3.identity_changed &&
                 o4.identity_changed && tr.identity_changes() == 1,
             "F35 identity change counted once (first present is not a change)");
      check3(o2.writes_delta == 30 && o3.zero_delta && tr.zero_delta_presents() == 1 &&
                 tr.writes_delta_sum() == 30,
             "F35 zero writes-delta present discriminated (guest alternating)");
      tr.NoteSnapshotOk();
      tr.NoteSnapshotFail();
      check3(tr.presents() == 4 && tr.snapshot_ok() == 1 && tr.snapshot_fail() == 1,
             "F35 snapshot ok/fail counters");
      // Guest-alternating audit: small/large writes-delta alternation
      // (clear+quad black frame between full composites) sums like
      // steady content, so the tracker must expose it directly.
      {
        tw2_present_snapshot::Tracker alt;
        alt.Observe(0x44CE2760, 12, 100);  // identity
        alt.Observe(0x44CE2760, 12, 130);  // delta 30 (full)
        auto a3 = alt.Observe(0x44CE2760, 12, 132);  // delta 2 (clear+quad)
        alt.Observe(0x44CE2760, 12, 162);            // delta 30
        alt.Observe(0x44CE2760, 12, 164);            // delta 2
        check3(a3.small_delta && a3.delta_swing && alt.small_delta_presents() == 2 &&
                   alt.delta_swings() == 3,
               "F35 small/large delta alternation discriminated (swings)");
        check3(alt.delta_window_min() == 2 && alt.delta_window_max() == 30 &&
                   alt.delta_window_last() == 2,
               "F35 delta window min/max/last");
        alt.ResetDeltaWindow();
        check3(alt.delta_window_min() == 0 && alt.delta_window_max() == 0 &&
                   alt.small_delta_presents() == 2 && alt.delta_swings() == 3,
               "F35 delta window resets, cumulative counters keep");
        tw2_present_snapshot::Tracker steady;
        steady.Observe(0x44CE2760, 12, 100);
        steady.Observe(0x44CE2760, 12, 130);  // 30
        steady.Observe(0x44CE2760, 12, 158);  // 28
        steady.Observe(0x44CE2760, 12, 189);  // 31
        check3(steady.delta_swings() == 0 && steady.small_delta_presents() == 0 &&
                   steady.delta_window_min() == 28 && steady.delta_window_max() == 31,
               "F35 steady content: no swings, no small deltas");
      }
      // Staging identity: buffer 0/1 are different textures+slots, each
      // stable across calls (no per-present allocation, no shared texture
      // between consecutive scan-outs).
      HostTexture *st0 = nullptr, *st1 = nullptr, *st0_again = nullptr;
      uint32_t slot0 = UINT32_MAX, slot1 = UINT32_MAX, slot0_again = UINT32_MAX;
      {
        std::lock_guard lock(s.mutex);
        st0 = DirectPresentTargetLocked(plume::RenderFormat::R8G8B8A8_UNORM, 1280, 720, slot0, 0);
        st1 = DirectPresentTargetLocked(plume::RenderFormat::R8G8B8A8_UNORM, 1280, 720, slot1, 1);
        st0_again =
            DirectPresentTargetLocked(plume::RenderFormat::R8G8B8A8_UNORM, 1280, 720, slot0_again, 0);
        check3(st0 && st1 && st0->texture && st1->texture &&
                   st0->texture.get() != st1->texture.get() && slot0 != slot1 &&
                   slot0 != UINT32_MAX && slot1 != UINT32_MAX,
               "F35 double-buffer staging: distinct texture+slot per buffer");
        check3(st0_again == st0 && slot0_again == slot0,
               "F35 staging identity stable per buffer (reused, not realloced)");
        // Fill buffer 0 with a known colour the way the snapshot copy
        // leaves it, then scan it out through the real present.
        std::vector<uint8_t> pixels(size_t(1280) * 720 * 4);
        for (size_t i = 0; i < size_t(1280) * 720; ++i) {
          pixels[i * 4 + 0] = 40;
          pixels[i * 4 + 1] = 180;
          pixels[i * 4 + 2] = 90;
          pixels[i * 4 + 3] = 255;
        }
        check3(Video::EnsureCommandListLocked() &&
                   Video::UploadRGBA8Locked(st0->texture.get(), 1280, 720, pixels.data()),
               "F35 staging upload recorded");
        st0->layout = plume::RenderTextureLayout::COPY_DEST;
      }
      PresentImage image;
      image.texture = st0->texture.get();
      image.layout = &st0->layout;
      image.descriptor = slot0;
      image.width = 1280;
      image.height = 720;
      image.source_width = 1280;
      image.source_height = 720;
      image.gamma = 1.0f;
      Video::Present(&image);
      Mean m = FrameMean();
      check3(Near(m.r, 40) && Near(m.g, 180) && Near(m.b, 90),
             "F35 snapshot staging scans out its copied colour");
    }

    // ---- F36: perf round 2 (resolve dedupe, swapchain cap, log diet) ----
    // After the flag cache: (a) duplicate full-screen colour resolves
    // (identical signature = same surface/generation/writes) were still
    // copied every time (`if (false && ...)` since the black-screen
    // hunt); (b) the scan-out quad ran at panel size 2400x1080 for a
    // 1280x720 picture; (c) the 2d579f6/27d5403 log diet periods and
    // the texture-periodic opt-in are pinned. Pure logic in
    // src/tw2_perf_round2.h, called by draw.cpp / renut_window.cpp /
    // plume_vulkan.cpp.
    {
      using namespace tw2_perf_round2;
      ResolveDedupeInput in;
      in.fits = in.whole_source = in.whole_dest = true;
      in.signature = in.stored_signature = 0x1234;
      in.resolve_skip_on = true;
      check3(ShouldSkipColourResolve(in),
             "F36 identical full-screen resolve deduped");
      ResolveDedupeInput v = in; v.stored_signature = 0x9999;
      check3(!ShouldSkipColourResolve(v),
             "F36 source written since (signature differs): resolve runs");
      v = in; v.signature = v.stored_signature = 0;
      check3(!ShouldSkipColourResolve(v),
             "F36 zero signature never deduped (nothing stored)");
      v = in; v.flags = 0x100;
      check3(!ShouldSkipColourResolve(v),
             "F36 resolve-and-clear never deduped (clear changes source)");
      v = in; v.whole_source = false;
      check3(!ShouldSkipColourResolve(v),
             "F36 partial-source resolve never deduped");
      v = in; v.whole_dest = false;
      check3(!ShouldSkipColourResolve(v),
             "F36 partial-dest resolve never deduped");
      v = in; v.dest_level = 1;
      check3(!ShouldSkipColourResolve(v), "F36 mip-level resolve never deduped");
      v = in; v.dest_handed_over = true;
      check3(!ShouldSkipColourResolve(v),
             "F36 handed-over dest never deduped (aliases a surface)");
      v = in; v.opt_out_flag = true;
      check3(!ShouldSkipColourResolve(v),
             "F36 tw2-no-resolve-dedupe opt-out restores always-copy");
      v = in; v.probe_flag = true;
      check3(!ShouldSkipColourResolve(v),
             "F36 resolve-magenta probe never deduped");
      v = in; v.resolve_skip_on = false;
      check3(!ShouldSkipColourResolve(v),
             "F36 tw2de_renut_resolve_skip off: no dedupe");
      // Traffic: 1280x720 RGBA16F (8 B) single-sample = read+write.
      check3(ResolveTrafficBytes(1280, 720, 8, 1) == 14745600ull,
             "F36 one skipped 720p RGBA16F resolve saves 14.7 MB traffic");
      check3(ResolveTrafficBytes(1280, 720, 4, 2) == 11059200ull,
             "F36 2x MSAA RGBA8 resolve traffic counts both samples");
      // Swapchain cap: fit 1280x720, aspect preserved, never upscale.
      Extent e = CapSwapchainExtent(2400, 1080);
      check3(e.width == 1280 && e.height == 576,
             "F36 POCO panel 2400x1080 caps to 1280x576 (aspect kept)");
      e = CapSwapchainExtent(1920, 1080);
      check3(e.width == 1280 && e.height == 720,
             "F36 1920x1080 caps to exactly 1280x720");
      e = CapSwapchainExtent(1280, 720);
      check3(e.width == 1280 && e.height == 720,
             "F36 1280x720 unchanged");
      e = CapSwapchainExtent(800, 480);
      check3(e.width == 800 && e.height == 480,
             "F36 smaller window never upscaled");
      e = CapSwapchainExtent(1080, 2400);
      check3(e.width == 324 && e.height == 720,
             "F36 portrait 1080x2400 caps to 324x720 (aspect kept)");
      e = CapSwapchainExtent(0, 0);
      check3(e.width == 0 && e.height == 0, "F36 zero extent passes through");
      // Fill saved on the panel: present quad + clear pixels.
      check3(uint64_t(2400) * 1080 == 2592000ull &&
                 uint64_t(1280) * 576 == 737280ull,
             "F36 capped swapchain is 0.74 Mpx vs 2.59 Mpx panel (-72%)");
      // Log diet periods pinned (present details /10 tallies, tallies
      // 5 s, guest dump 60 s, descriptor null 1-in-600).
      check3(kPresentDetailPeriod == 10 && kTallyPeriodMs == 5000 &&
                 kGuestDumpPeriodMs == 60000 && kDescriptorNullPeriod == 600,
             "F36 log diet periods pinned");
      check3(DietDue(0, 10) && DietDue(10, 10) && !DietDue(1, 10) &&
                 !DietDue(9, 10) && !DietDue(0, 0),
             "F36 diet throttle fires 1-in-N only");
    }

    // ---- F37: async IO completion + cache persistence + pacing ----
    // 572: ~5.8 fps, FUSE-busy streaming thread, shader store opened
    // empty, pipeline cache tag mismatch, no cache save in 580 s.
    // Pure logic in src/tw2_real_fix.h, called by
    // tw2_import_overrides.cpp / plume_vulkan_tw2de_ext.cpp /
    // tw2de_renut_tuning.cpp / shader_store.cpp / tw2de_spin_waits.cpp.
    {
      using namespace tw2_real_fix;
      // (a) IO completion: SDK completed the block -> untouched.
      auto d = DecideIoCompletion(0, 0, 65536, true, true);
      check3(!d.repair_block && !d.signal_event,
             "F37 SDK-completed IoStatus block untouched");
      // Genuinely pending -> untouched.
      d = DecideIoCompletion(kStatusPending, kStatusPending, 65536, true, true);
      check3(!d.repair_block, "F37 pending IO left pending");
      // Final result, block still pending -> repair + signal event.
      d = DecideIoCompletion(0, kStatusPending, 65536, true, true);
      check3(d.repair_block && d.status == 0 && d.information == 65536 &&
                 d.signal_event,
             "F37 completed IO with pending block repaired + event signalled");
      // EOF: information 0, no length lie.
      d = DecideIoCompletion(kStatusEndOfFile, kStatusPending, 65536, false, true);
      check3(d.repair_block && d.status == kStatusEndOfFile &&
                 d.information == 0 && !d.signal_event,
             "F37 EOF completion repaired with zero information");
      // No block -> nothing to repair.
      d = DecideIoCompletion(0, kStatusPending, 1, true, false);
      check3(!d.repair_block, "F37 no IoStatus block, no repair");
      check3(IsSlowIo(20) && !IsSlowIo(19), "F37 slow-IO threshold 20 ms");
      // (b) Pipeline cache tag: exact + legacy adopted, foreign rejected.
      check3(AcceptPipelineCacheSidecar(PipelineCacheTag(),
                                       std::strlen(PipelineCacheTag())),
             "F37 current pipeline-cache tag accepted");
      const char *legacy =
          "renut|layout 0|spirv 0 0|entries 0|translator D856BAB30FCDCDD0";
      check3(AcceptPipelineCacheSidecar(legacy, std::strlen(legacy)),
             "F37 legacy translator-folded tag adopted once (warm cache kept)");
      check3(!AcceptPipelineCacheSidecar("renut|other", 11) &&
                 !AcceptPipelineCacheSidecar("", 0) &&
                 !AcceptPipelineCacheSidecar(nullptr, 0),
             "F37 foreign/empty pipeline-cache sidecar rejected");
      // Save cadence.
      PipelineSaveInput ps;
      ps.builds = 33; ps.saved_builds = 0; ps.now_ms = 100000;
      ps.last_save_ms = 95000; ps.last_build_ms = 95000; ps.first_save = true;
      check3(!PipelineSaveDue(ps), "F37 first save waits for 10 s quiet");
      ps.last_build_ms = 89000;
      check3(PipelineSaveDue(ps), "F37 first save at 10 s quiet");
      ps.first_save = false; ps.last_save_ms = 50000; ps.last_build_ms = 99000;
      check3(!PipelineSaveDue(ps), "F37 no save inside the 60 s floor");
      ps.now_ms = 110000;
      check3(PipelineSaveDue(ps),
             "F37 save once a minute even while pipelines keep building");
      ps.saved_builds = ps.builds;
      check3(!PipelineSaveDue(ps), "F37 nothing built, nothing saved");
      // Shader-store sync cadence.
      ShaderStoreSyncInput ss;
      ss.pending_bytes = 1 << 20; ss.unsynced_records = 137;
      ss.now_ms = 100000; ss.batch_started_ms = 90000;
      ss.last_append_ms = 99000;
      check3(!ShaderStoreSyncDue(ss),
             "F37 shader batch held while appends are fresh");
      ss.last_append_ms = 94000;
      check3(ShaderStoreSyncDue(ss),
             "F37 shader batch flushes after 5 s idle (menu run)");
      ss.last_append_ms = 99000; ss.batch_started_ms = 60000;
      check3(ShaderStoreSyncDue(ss), "F37 shader batch flushes at 30 s old");
      ss.batch_started_ms = 90000; ss.pending_bytes = 8ull << 20;
      check3(ShaderStoreSyncDue(ss), "F37 shader batch flushes at 8 MB");
      ss.unsynced_records = 0;
      check3(!ShaderStoreSyncDue(ss), "F37 nothing pending, no sync");
      // (c) Pacing backoff.
      check3(SpinWaitAction(0) == SpinAction::kSpin &&
                 SpinWaitAction(15) == SpinAction::kSpin &&
                 SpinWaitAction(16) == SpinAction::kYield &&
                 SpinWaitAction(63) == SpinAction::kYield &&
                 SpinWaitAction(64) == SpinAction::kSleep,
             "F37 spin-wait escalates spin -> yield -> sleep");
      check3(SpinSleepUs(64) == 50 && SpinSleepUs(128) == 100 &&
                 SpinSleepUs(192) == 200 && SpinSleepUs(100000) == 200,
             "F37 spin sleep 50 us doubling to a 200 us cap");
      YieldWindow yw;
      bool slept = false;
      for (int i = 0; i < 1000; ++i) slept |= YieldShouldSleep(yw, 1000);
      check3(!slept, "F37 ordinary yields pass through");
      check3(YieldShouldSleep(yw, 1000),
             "F37 tight yield loop (>1000/10 ms) sleeps");
      check3(!YieldShouldSleep(yw, 1011),
             "F37 yield window resets after 10 ms");
    }

    // ---- F38: direct-call override engagement + APC gap (572 loading) ----
    // Every device log to 572 has zero [wait]/[xam] override lines and
    // "last wait none x0": direct bl compiles to __imp__Name(ctx, base)
    // and never consults the table/registrar the overrides repointed, so
    // F37's IO repair would not engage either. The fix rewrites generated
    // direct call sites (tools/patches/tw2_import_overrides.py DIRECT_CALLS,
    // self-tested there and count-asserted in the device build). The pure
    // decision proven here: a repair with an ApcRoutine handed in must flag
    // the unqueued APC, because block+event repair alone does not wake an
    // alertable waiter.
    {
      using namespace tw2_real_fix;
      auto d = DecideIoCompletion(0, kStatusPending, 65536, true, true, true);
      check3(d.repair_block && d.signal_event && d.apc_unqueued,
             "F38 repair with ApcRoutine flags APC not queued");
      d = DecideIoCompletion(0, kStatusPending, 65536, true, true, false);
      check3(d.repair_block && !d.apc_unqueued,
             "F38 repair without ApcRoutine has no APC gap");
      d = DecideIoCompletion(0, 0, 65536, true, true, true);
      check3(!d.repair_block && !d.apc_unqueued,
             "F38 SDK-completed block with ApcRoutine untouched");
      d = DecideIoCompletion(kStatusPending, kStatusPending, 65536, true,
                             true, true);
      check3(!d.repair_block && !d.apc_unqueued,
             "F38 in-flight IO with ApcRoutine left pending");
    }

    // ---- F39: beyond F38 -- APC evidence legs + scatter/gather ----
    // F38 flagged only the repair leg. The silent legs matter: SDK
    // completes the block but drops the APC (alertable waiter stalls
    // with a healthy block) vs guest never uses APCs. ClassifyApc-
    // Completion names each leg for the capped [io] APC-bearing log;
    // the wait entry log (alertable flag + result incl. STATUS_USER_APC
    // 0xC0) is the other half. Scatter/gather share NtReadFile's
    // register layout (r9 = total length), so the same decision
    // repairs them -- pinned here with a segment-total length.
    {
      using namespace tw2_real_fix;
      check3(ClassifyApcCompletion(0, 0, true, true) ==
                 ApcEvidence::kBlockCompleted,
             "F39 APC + SDK-completed block = block-completed-apc-unknown");
      check3(ClassifyApcCompletion(kStatusPending, kStatusPending, true,
                                   true) == ApcEvidence::kStillPending,
             "F39 APC + pending result/block = still-pending");
      check3(ClassifyApcCompletion(0, kStatusPending, true, true) ==
                 ApcEvidence::kRepairUnqueued,
             "F39 APC + final result, pending block = repair-apc-not-queued");
      check3(ClassifyApcCompletion(0, kStatusPending, false, true) ==
                 ApcEvidence::kNone &&
                 ClassifyApcCompletion(0, 0, true, false) ==
                     ApcEvidence::kNone,
             "F39 no APC or no block = no evidence leg");
      check3(std::strcmp(ApcEvidenceName(ApcEvidence::kBlockCompleted),
                         "block-completed-apc-unknown") == 0 &&
                 std::strcmp(ApcEvidenceName(ApcEvidence::kRepairUnqueued),
                             "repair-apc-not-queued") == 0,
             "F39 APC evidence names stable for log grep");
      // Scatter/gather: segment total 3x64KiB, final result, block
      // left pending -> repair with information = total length.
      auto d = DecideIoCompletion(0, kStatusPending, 3 * 65536, true, true,
                                  true);
      check3(d.repair_block && d.information == 3 * 65536 &&
                 d.signal_event && d.apc_unqueued,
             "F39 scatter/gather total-length completion repaired");
    }

    // ---- F42: ExCreateThread frame safety beyond F39 ----
    // Forcing SUSPENDED without a guaranteed resume path strands the
    // thread forever. F39 required pThreadId; F42 also requires a
    // non-null base and accepts the handle out-param as the second
    // lookup path (tid written 0). Guest-suspended threads are framed
    // but never resumed by the override. Frame bytes never come out
    // of the 0x4000 guest minimum and never exceed 0x2000.
    {
      using namespace tw2_real_fix;
      auto d = DecideThreadFrame(true, 0x70001000, 0x70001004, 0);
      check3(d.can_frame && d.resume_after,
             "F42 both out-params: frame + resume");
      d = DecideThreadFrame(true, 0x70001000, 0, 0);
      check3(d.can_frame && d.resume_after,
             "F42 NULL pThreadId: handle path still frames + resumes");
      d = DecideThreadFrame(true, 0, 0x70001004, 0);
      check3(d.can_frame && d.resume_after,
             "F42 NULL pHandle: tid path still frames + resumes");
      d = DecideThreadFrame(true, 0, 0, 0);
      check3(!d.can_frame && !d.resume_after,
             "F42 no out-param: forward exactly as guest made it");
      d = DecideThreadFrame(false, 0x70001000, 0x70001004, 0);
      check3(!d.can_frame && !d.resume_after,
             "F42 null base: never force suspended");
      d = DecideThreadFrame(true, 0x70001000, 0x70001004, 0x1);
      check3(d.can_frame && !d.resume_after,
             "F42 guest-suspended: frame, do not resume");
      check3(ThreadFrameBytes(0) == 0 && ThreadFrameBytes(0x4000) == 0 &&
                 ThreadFrameBytes(0x6000) == 0x2000 &&
                 ThreadFrameBytes(0x100000) == 0x2000,
             "F42 frame bytes bounded by minimum + 0x2000 cap");
    }

    // ---- F33: menu text/colour shape, shipped defaults (build 572) ----
    // 572 device: escapes off, white squares gone, menu/loading text
    // readable, title gold. Census shape: glyph COLOR0 grey 0.4 (391A),
    // UI COLOR1 white alpha 0.6 (8A85: oC.rgb=COLOR1.rgb,
    // oC.a=COLOR1.a*tex.a), blend 07010706 SrcAlpha/InvSrcAlpha,
    // alpha-only BC3 atlas identity (AAAA off), present gamma 1.0,
    // swapchain RGBA8_UNORM + BC3_UNORM (no sRGB decode/encode).
    // Legs run with ALL escapes at shipped default OFF; each leg's
    // numbers separate guest semantics from every escape:
    //  (a) colour atlas x grey-0.4 COLOR: gold*0.4 at alpha 238/255
    //      over the red clear (COLOR-white would saturate R~255).
    //  (b) alpha-only identity atlas x white COLOR alpha 0.6:
    //      oC=(0,0,0,0.56) SrcAlpha darkens red to ~112, G/B 0
    //      (force-opaque: R~0; AAAA: grey ~143; COLOR-white: R~17).
    //  (c) mid-grey const through present: 128/64/32 verbatim
    //      (a pow gamma would lift 0.5 to ~186).
    {
      unsetenv("TW2_FLAG_tw2_force_opaque_txt");
      unsetenv("TW2_FLAG_tw2_color_white_txt");
      unsetenv("TW2_FLAG_tw2_alpha_mask_rgb_txt");
      // (a) colour-present BC3: alpha endpoints 238, colour endpoints
      // gold RGB565 (31,45,0), indices 0.
      const uint32_t kBc3GoldVa = make_bc3(0x0802C000, 0x08047000, 64, 64);
      for (uint32_t i = 0; i < 256; ++i) {
        uint8_t *blk = guest + 0x08047000 + i * 16;
        blk[8] = 0xA0; blk[9] = 0xFD; blk[10] = 0xA0; blk[11] = 0xFD;
        blk[12] = blk[13] = blk[14] = blk[15] = 0;
      }
      Mean a = run_case("F33 gold atlas x grey0.4 COLOR default",
                        make_decl(kD3dColorType, 24),
                        make_vb(0x0803F800, 24, 24, 0xFF666666), 24, kBc3GoldVa,
                        0x07010706);
      check3(a.r > 85 && a.r < 150 && a.g > 40 && a.g < 95 && a.b < 30 &&
                 a.r > a.g && a.g > a.b,
             "F33 guest COLOR grey0.4 tints colour atlas (no color-white)");
      // (b) alpha-only identity atlas, fresh VA (bind memo).
      const uint32_t kBc3MaskVa = make_bc3(0x0802D000, 0x08048000, 64, 64);
      Mean b = run_case("F33 mask identity x white COLOR a0.6 default",
                        make_decl(kD3dColorType, 24),
                        make_vb(0x0803F800, 24, 24, 0x99FFFFFF), 24, kBc3MaskVa,
                        0x07010706);
      check3(b.r > 80 && b.r < 150 && b.g < 25 && b.b < 25,
             "F33 identity mask + SrcAlpha darkens only (no white square)");
      // (c) present gamma identity.
      cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa;
      cur_stride = 32; cur_surface_va = kSurfaceVa;
      cur_ps_const[0] = 0.5f; cur_ps_const[1] = 0.25f;
      cur_ps_const[2] = 0.125f; cur_ps_const[3] = 1.0f;
      Mean c = draw_and_read(make_snapshot(ps_const_va, 0x00010001, false),
                             "F33 present gamma identity mid-grey");
      check3(Near(c.r, 128) && Near(c.g, 64) && Near(c.b, 32),
             "F33 present gamma 1.0: mid-grey verbatim (no pow/sRGB lift)");
      cur_ps_const[0] = 1.0f; cur_ps_const[1] = 0.0f;
      cur_ps_const[2] = 1.0f; cur_ps_const[3] = 1.0f;
      // Restore the opt-ins F12+ fixtures were written under.
      setenv("TW2_FLAG_tw2_force_opaque_txt", "1", 1);
      setenv("TW2_FLAG_tw2_alpha_mask_rgb_txt", "1", 1);
    }

    // ---- F40: clear-load render-pass variant (perf beyond 576) ----
    // Every plume pass loads every attachment (loadOp LOAD); when the
    // first op after a target switch is a full-framebuffer clear, that
    // load is discarded unread. The variant defers the clear into the
    // pass begin as loadOp CLEAR (uncleared attachments keep LOAD).
    // Pure legs pin the deferral decision; picture legs run the same
    // half-alpha-over-red-clear scene with the variant on and opted
    // out and require the identical mean, with the engagement counter
    // moving only when on. The red clear is load-bearing here: losing
    // it (stale magenta underneath) shifts R up and G down.
    {
      using namespace tw2_clear_load;
      check3(RectCoversFramebuffer(0, 0, 1280, 720, 1280, 720) &&
                 RectCoversFramebuffer(-8, -8, 1296, 728, 1280, 720),
             "F40 full/overshoot rect covers framebuffer");
      check3(!RectCoversFramebuffer(0, 0, 1279, 720, 1280, 720) &&
                 !RectCoversFramebuffer(1, 0, 1280, 720, 1280, 720) &&
                 !RectCoversFramebuffer(0, 0, 1280, 719, 1280, 720),
             "F40 undershoot rect does not cover (load preserved)");
      check3(CanDeferColorClear(false, true, 0, 1, false) &&
                 CanDeferColorClear(false, true, 1, 2, false),
             "F40 colour clear defers before pass begin (incl MRT subset)");
      check3(!CanDeferColorClear(true, true, 0, 1, false) &&
                 !CanDeferColorClear(false, false, 0, 1, false) &&
                 !CanDeferColorClear(false, true, 0, 1, true) &&
                 !CanDeferColorClear(false, true, 2, 2, false),
             "F40 no defer mid-pass / partial / opt-out / bad index");
      check3(CanDeferDepthClear(false, true, true, true, true, false, true, false) &&
                 CanDeferDepthClear(false, true, true, false, false, false, true, false),
             "F40 depth defers when both aspects clear or no stencil");
      check3(!CanDeferDepthClear(false, true, true, false, true, false, true, false) &&
                 !CanDeferDepthClear(false, true, false, true, true, false, true, false) &&
                 !CanDeferDepthClear(false, true, true, true, true, true, true, false),
             "F40 no defer when stencil/depth preserved or read-only");
      check3(LoadBytesAvoided(1280, 720, 4, 1) == 3686400ull &&
                 LoadBytesAvoided(1280, 720, 8, 4) == 29491200ull &&
                 DepthClearValueIndex(2) == 2,
             "F40 load bytes avoided + depth clear-value index");

      uint64_t counters[3] = {};
      cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa;
      cur_stride = 32; cur_surface_va = kSurfaceVa;
      cur_ps_const[0] = 0.0f; cur_ps_const[1] = 1.0f;
      cur_ps_const[2] = 0.0f; cur_ps_const[3] = 0.5f;
      unsetenv("TW2_NO_CLEAR_LOAD");
      unsetenv("TW2_FLAG_tw2_force_opaque_txt");  // guest blend, so the red clear is load-bearing
      Tw2ClearLoadCounters(counters);
      const uint64_t passes_before = counters[0];
      Mean on = draw_and_read(make_snapshot(ps_const_va, 0x07010706, false),
                              "F40 clear-load on half-alpha over red clear");
      Tw2ClearLoadCounters(counters);
      check3(counters[0] > passes_before,
             "F40 clear-load engaged (counter moved)");
      check3(Near(on.r, 128) && Near(on.g, 128) && Near(on.b, 0),
             "F40 clear-load picture: half green over red clear");
      const uint64_t passes_on = counters[0];
      setenv("TW2_NO_CLEAR_LOAD", "1", 1);
      Mean off = draw_and_read(make_snapshot(ps_const_va, 0x07010706, false),
                               "F40 clear-load off half-alpha over red clear");
      Tw2ClearLoadCounters(counters);
      check3(counters[0] == passes_on,
             "F40 opt-out records no clear-load pass");
      check3(Near(off.r, on.r) && Near(off.g, on.g) && Near(off.b, on.b),
             "F40 picture identical with variant on and off");
      unsetenv("TW2_NO_CLEAR_LOAD");
      setenv("TW2_FLAG_tw2_force_opaque_txt", "1", 1);
      cur_ps_const[0] = 1.0f; cur_ps_const[1] = 0.0f;
      cur_ps_const[2] = 1.0f; cur_ps_const[3] = 1.0f;
    }

    // ---- F43: lean Vulkan barriers (perf beyond 578, verdict item 2) ----
    // Every plume barriers() call recorded MEMORY_READ|WRITE on both
    // sides and BOTTOM_OF_PIPE in the dst stage mask, so read-only ->
    // read-only transitions (SHADER_READ <-> COPY_SOURCE in the
    // resolve/present chains) claimed outstanding writes and
    // serialised every following stage. The fix narrows direction
    // only: a read-only side claims MEMORY_READ, UNKNOWN claims 0,
    // write sides and buffer barriers stay maximal, and BOTTOM
    // leaves the dst mask only when stages were declared and no
    // target is PRESENT. Pure legs pin the decisions; picture legs
    // run the F40 scene (upload COPY_DEST->SHADER_READ, resolve and
    // present barriers) with lean on and opted out and require the
    // identical mean, counters moving only when on.
    {
      using namespace tw2_lean_barrier;
      check3(SrcAccess(true, false, false) == Access::ReadOnly &&
                 DstAccess(true, false) == Access::ReadOnly,
             "F43 read-only side claims no writes (read->read lean)");
      check3(SrcAccess(false, false, false) == Access::Maximal &&
                 DstAccess(false, false) == Access::Maximal,
             "F43 write side stays maximal (flush/invalidate kept)");
      check3(SrcAccess(false, true, false) == Access::None &&
                 SrcAccess(true, true, false) == Access::None,
             "F43 UNKNOWN old layout claims nothing (contents discarded)");
      check3(SrcAccess(true, false, true) == Access::Maximal &&
                 SrcAccess(false, true, true) == Access::Maximal &&
                 DstAccess(true, true) == Access::Maximal,
             "F43 opt-out restores maximal access everywhere");
      check3(DropDstBottom(true, false, false) &&
                 !DropDstBottom(false, false, false) &&
                 !DropDstBottom(true, true, false) &&
                 !DropDstBottom(true, false, true),
             "F43 dst BOTTOM drops only declared-stage non-present");

      uint64_t counters[3] = {};
      cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa;
      cur_stride = 32; cur_surface_va = kSurfaceVa;
      cur_ps_const[0] = 0.0f; cur_ps_const[1] = 1.0f;
      cur_ps_const[2] = 0.0f; cur_ps_const[3] = 0.5f;
      unsetenv("TW2_NO_LEAN_BARRIER");
      unsetenv("TW2_FLAG_tw2_force_opaque_txt");  // guest blend, red clear load-bearing
      Tw2LeanBarrierCounters(counters);
      const uint64_t narrowed_before = counters[1];
      const uint64_t dropped_before = counters[2];
      Mean on = draw_and_read(make_snapshot(ps_const_va, 0x07010706, false),
                              "F43 lean barriers on half-alpha over red clear");
      Tw2LeanBarrierCounters(counters);
      check3(counters[1] > narrowed_before && counters[2] > dropped_before,
             "F43 lean barriers engaged (narrowed + BOTTOM dropped)");
      check3(Near(on.r, 128) && Near(on.g, 128) && Near(on.b, 0),
             "F43 lean picture: half green over red clear");
      const uint64_t narrowed_on = counters[1];
      const uint64_t dropped_on = counters[2];
      setenv("TW2_NO_LEAN_BARRIER", "1", 1);
      Mean off = draw_and_read(make_snapshot(ps_const_va, 0x07010706, false),
                               "F43 lean barriers off half-alpha over red clear");
      Tw2LeanBarrierCounters(counters);
      check3(counters[1] == narrowed_on && counters[2] == dropped_on,
             "F43 opt-out records no lean barrier");
      check3(Near(off.r, on.r) && Near(off.g, on.g) && Near(off.b, on.b),
             "F43 picture identical with lean on and off");
      unsetenv("TW2_NO_LEAN_BARRIER");
      setenv("TW2_FLAG_tw2_force_opaque_txt", "1", 1);
      cur_ps_const[0] = 1.0f; cur_ps_const[1] = 0.0f;
      cur_ps_const[2] = 1.0f; cur_ps_const[3] = 1.0f;
    }

    // ---- F46: GPU untile on Vulkan (perf beyond F43) ----
    // Upload's GPU untile was IsDeko3D()-gated in textures.cpp and
    // draw.cpp, so Android/Vulkan CPU-untiled every large tiled
    // level of a streaming burst although the stream_convert
    // pipeline/shader/barriers are backend-generic. Pure legs pin
    // the backend/level decisions; picture legs bind a fresh
    // 512x512 tiled fmt6 endian2 texture (1 MiB level, quadrant
    // pattern so a permuted untile moves colour between quadrants)
    // with GPU untile on and opted out (a second fresh header, so
    // both really upload) and require identical quadrant means,
    // the counter moving only when on.
    {
      using namespace tw2_gpu_untile;
      check3(BackendOn(Backend::Vulkan, false) && BackendOn(Backend::Deko3D, false),
             "F46 GPU untile on for Vulkan and deko3d");
      check3(!BackendOn(Backend::D3D12, false),
             "F46 D3D12 keeps the CPU untile (unproven sequence)");
      check3(!BackendOn(Backend::Vulkan, true) && !BackendOn(Backend::Deko3D, true),
             "F46 tw2-no-gpu-untile opt-out restores CPU untile");
      check3(LevelEligible(kMinLevelBytes, 16) && LevelEligible(1u << 20, 4) &&
                 LevelEligible(kMinLevelBytes, 8),
             "F46 levels >=64 KiB with 4/8/16-byte blocks eligible");
      check3(!LevelEligible(kMinLevelBytes - 1, 16) && !LevelEligible(1u << 20, 12) &&
                 !LevelEligible(1u << 20, 2) && !LevelEligible(1u << 20, 32) &&
                 !LevelEligible(1u << 20, 0),
             "F46 small levels and non-kernel block sizes stay CPU");
      // Export-window slice: Vulkan only with the real binding-6 SSBO
      // (without it the window holds only its seed), deko3d as before,
      // D3D12 and the opt-out keep the wait + guest upload; a Vulkan
      // window past binding 6's 128 MiB cap keeps the wait too.
      check3(ExportWindowOn(Backend::Vulkan, false, true) &&
                 ExportWindowOn(Backend::Deko3D, false, false),
             "F46 export-window untile on for Vulkan+real SSBO and deko3d");
      check3(!ExportWindowOn(Backend::Vulkan, false, false) &&
                 !ExportWindowOn(Backend::D3D12, false, true),
             "F46 export-window untile off without real SSBO / on D3D12");
      check3(!ExportWindowOn(Backend::Vulkan, true, true) &&
                 !ExportWindowOn(Backend::Deko3D, true, false),
             "F46 export-window untile opt-out restores the wait");
      check3(ExportWindowRangeOk(Backend::Vulkan, 0, kExportWindowMaxBytes) &&
                 ExportWindowRangeOk(Backend::Vulkan, kExportWindowMaxBytes - 4, 4) &&
                 !ExportWindowRangeOk(Backend::Vulkan, kExportWindowMaxBytes - 4, 8) &&
                 !ExportWindowRangeOk(Backend::Vulkan, kExportWindowMaxBytes, 4) &&
                 ExportWindowRangeOk(Backend::Deko3D, kExportWindowMaxBytes, 4),
             "F46 export-window range capped at 128 MiB on Vulkan only");

      auto tiled_off = [](uint32_t x, uint32_t y, uint32_t pitch) {
        auto align_mask = [](uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); };
        const uint32_t tiles_per_row = align_mask(pitch, 32) >> 5;
        const uint32_t shift = 2 + 6;  // 4-byte blocks (fmt6)
        const uint32_t tile = (((x >> 5) + (y >> 5) * tiles_per_row) << shift) & 0x1FFFFFFFu;
        const uint32_t micro = (((x & 7) + ((y << 2) & 0x18)) << shift) >> 6;
        const uint32_t a = 2 * (tile + (micro & ~0xFu)) + (micro & 0xF) +
                           (((y >> 3) & 1) << shift) + ((y & 1) << 4);
        const uint32_t b = ((2 * ((x >> 3) + ((y >> 2) & 2))) & 6) + ((y >> 4) & 1);
        return ((b & 1) << 11) + (((a >> 6) & 7) << 8) + ((b & ~1u) << 5) +
               ((a & ~0x1FFu) << 3) + (a & 0x3F);
      };
      // Quadrant pattern, guest bytes [FF,B,G,R] (F17's endian2 fill):
      // three quadrants R200 G100 B50, bottom-right R20 G220 B180.
      auto make_f46_tex = [&](uint32_t va, uint32_t data_va) {
        for (uint32_t y = 0; y < 512; ++y)
          for (uint32_t x = 0; x < 512; ++x) {
            uint8_t *t = guest + data_va + tiled_off(x, y, 512);
            const bool hot = x >= 256 && y >= 256;
            t[0] = 0xFF;
            t[1] = hot ? 180 : 50;
            t[2] = hot ? 220 : 100;
            t[3] = hot ? 20 : 200;
          }
        put32(va + 0x00, 0x100000 | 3);
        put32(va + 0x04, 1);
        put32(va + 0x1C + 0, 2 | (2u << 10) | (2u << 13) | (2u << 16) | (16u << 22) | (1u << 31));
        put32(va + 0x1C + 4, 6 | (2u << 6) | (data_va & ~0xFFFu));  // fmt6 endian2
        put32(va + 0x1C + 8, 511u | (511u << 13));                  // 512x512
        put32(va + 0x1C + 12, (0x688u << 1) | (1u << 19) | (1u << 21) | (2u << 23));
        put32(va + 0x1C + 16, 0);
        put32(va + 0x1C + 20, 1u << 9);  // dimension 2D
        return va;
      };
      // Quadrant means of the last presented frame, for the spatial
      // A/B a whole-frame mean cannot do (permutation-invariant).
      auto quadrant_means = [&]() {
        std::array<std::array<double, 3>, 4> q{};
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        if (!renut::gpu::LastHeadlessFrame(rgba, w, h) || !w || !h)
          return q;
        uint64_t sum[4][3] = {};
        uint64_t n[4] = {};
        for (uint32_t y = 0; y < h; y += 4)
          for (uint32_t x = 0; x < w; x += 4) {
            const uint32_t quad = (x >= w / 2 ? 1 : 0) + (y >= h / 2 ? 2 : 0);
            const uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
            for (int c = 0; c < 3; ++c)
              sum[quad][c] += p[c];
            ++n[quad];
          }
        for (int quad = 0; quad < 4; ++quad)
          for (int c = 0; c < 3; ++c)
            q[quad][c] = n[quad] ? double(sum[quad][c]) / double(n[quad]) : 0;
        return q;
      };

      uint64_t counters[2] = {};
      cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa;
      cur_stride = 32; cur_surface_va = kSurfaceVa;
      unsetenv("TW2_FLAG_tw2_no_gpu_untile_txt");
      Tw2GpuUntileCounters(counters);
      const uint64_t levels_before = counters[0];
      cur_tex_va = make_f46_tex(0x0804F000, 0x13000000);
      Mean on = draw_and_read(make_snapshot(ps_tex_va, 0x00010001, true),
                              "F46 GPU-untiled 512x512 tiled fmt6");
      const auto quad_on = quadrant_means();
      Tw2GpuUntileCounters(counters);
      check3(counters[0] > levels_before && counters[1] >= (1u << 20),
             "F46 GPU untile engaged on Vulkan (counter + bytes)");
      // Mean of 3 quadrants (200,100,50) + 1 quadrant (20,220,180),
      // R/B order either way (F17); a black/red-clear frame fails.
      const bool mean_ok = ((Near(on.r, 155) && Near(on.b, 82)) ||
                            (Near(on.r, 82) && Near(on.b, 155))) &&
                           Near(on.g, 130);
      check3(mean_ok, "F46 GPU-untiled quadrant pattern reaches the fetch");
      const uint64_t levels_on = counters[0];
      setenv("TW2_FLAG_tw2_no_gpu_untile_txt", "1", 1);
      cur_tex_va = make_f46_tex(0x0804F100, 0x13800000);
      Mean off = draw_and_read(make_snapshot(ps_tex_va, 0x00010001, true),
                               "F46 CPU-untiled 512x512 tiled fmt6 (opt-out)");
      const auto quad_off = quadrant_means();
      Tw2GpuUntileCounters(counters);
      check3(counters[0] == levels_on, "F46 opt-out records no GPU untile");
      bool quad_same = true;
      for (int quad = 0; quad < 4; ++quad)
        for (int c = 0; c < 3; ++c)
          quad_same &= Near(quad_off[quad][c], quad_on[quad][c]);
      check3(quad_same && Near(off.r, on.r) && Near(off.g, on.g) && Near(off.b, on.b),
             "F46 picture identical GPU vs CPU untile (quadrants)");
      unsetenv("TW2_FLAG_tw2_no_gpu_untile_txt");
      cur_tex_va = kTexVa;
    }

    // ---- F41: swapchain image-count ratchet (572 log: 4 -> 6 -> 11) ----
    // plume_vulkan resize() asked minImageCount = desc.textureCount and
    // then stored the retrieved count back into desc.textureCount, so
    // each rebuild requested at least the previous actual count and a
    // driver returning more than the minimum ratcheted it up for good.
    // The fix pins `requested` at creation and records retrieved counts
    // only as `actual` (tw2_perf_round2::SwapchainImageCounts, called by
    // VulkanSwapChain ctor/resize). Simulate the 572 driver sequence:
    // whatever the minimum asked, it hands back 4, then 6, then 11.
    {
      using namespace tw2_perf_round2;
      SwapchainImageCounts counts;
      counts.requested = 4;  // clamped request pinned at creation
      const uint32_t driver_returns[] = {4, 6, 11, 11, 11};
      bool request_stable = true;
      bool actual_tracks = true;
      for (uint32_t retrieved : driver_returns) {
        if (counts.RequestForCreate(2, 16) != 4)
          request_stable = false;
        counts.RecordRetrieved(retrieved);
        if (counts.actual != retrieved || counts.requested != 4)
          actual_tracks = false;
      }
      check3(request_stable,
             "F41 repeated resize never ratchets the request (4,6,11...)");
      check3(actual_tracks,
             "F41 retrieved count lands in actual only, requested pinned");
      // The old shape, for contrast: request := previous retrieved
      // would ask 11 by the third rebuild of the same sequence.
      uint32_t old_request = 4;
      for (uint32_t retrieved : driver_returns)
        old_request = retrieved;
      check3(old_request == 11 && counts.RequestForCreate(2, 16) == 4,
             "F41 old shape asks 11 where the fix still asks 4");
      // Surface bounds still win over the pinned request, without
      // rewriting it: a higher floor raises this create only, a lower
      // ceiling caps it, max 0 is no limit, degenerate max < min keeps
      // the floor.
      check3(counts.RequestForCreate(5, 16) == 5 &&
                 counts.RequestForCreate(2, 16) == 4,
             "F41 surface floor raises one create, request not rewritten");
      check3(counts.RequestForCreate(2, 3) == 3 &&
                 counts.RequestForCreate(2, 0) == 4 &&
                 counts.RequestForCreate(6, 3) == 6,
             "F41 ceiling caps, max 0 unlimited, max<min keeps floor");
      SwapchainImageCounts small;
      small.requested = 1;
      check3(small.RequestForCreate(2, 16) == 2,
             "F41 request below surface minimum raised to minimum");
    }

    // ---- F44: audio quantum pacing + XMA stub spin guards ----
    // F34's virtual clock pumped the guest mixer at 60 Hz, but a 360
    // render-driver quantum is 256 samples at 48 kHz = 187.5/s and
    // the mixer submits one frame per callback, so the clock ran at
    // 32% of real time and a CRI movie pacing on samples consumed
    // would crawl even with registration fixed. The old schedule also
    // burst immediate callbacks when a round ran slower than the
    // period (resync only at 4 periods behind). Pure logic in
    // src/tw2_audio_clock.h, used by renut_host_glue.cpp.
    {
      using namespace tw2_audio_clock;
      check3(kQuantumNs == 5333333 && DecideQuantumNs(false) == kQuantumNs,
             "F44 quantum is 256 samples at 48 kHz (187.5/s, not 60 Hz)");
      check3(DecideQuantumNs(true) == 16666666,
             "F44 legacy 60 Hz escape keeps the old period");
      // 60 Hz would need 3.125 callbacks to cover one quantum-second
      // of guest audio: pin the ratio the intro pacing was off by.
      check3(kLegacyQuantumNs * 8 == kQuantumNs * 25 + 3,
             "F44 legacy period is 3.125x the quantum (clock at 32%)");
      const int64_t q = kQuantumNs;
      NextStart on_time = DecideNextStart(10 * q, 10 * q - 1000, q);
      check3(on_time.start_ns == 10 * q && on_time.dropped == 0,
             "F44 on-time round keeps the schedule");
      NextStart slightly_late = DecideNextStart(10 * q, 10 * q + q / 2, q);
      check3(slightly_late.start_ns == 10 * q && slightly_late.dropped == 0,
             "F44 under one quantum late: one immediate catch-up only");
      // Callback slower than the quantum (8 ms vs 5.333 ms): second
      // round ends 16 ms after a 10.666 ms schedule -> resync a full
      // period out, one quantum counted dropped, no burst.
      NextStart slow = DecideNextStart(2 * q, 16000000, q);
      check3(slow.dropped == 1 && slow.start_ns == 16000000 + q,
             "F44 slow callback resyncs, drops 1 quantum, no burst");
      NextStart spin = DecideNextStart(q, 100000000, q);
      check3(spin.dropped == 17 && spin.start_ns == 100000000 + q,
             "F44 100 ms callback drops 17 quanta, resyncs one period out");
      NextStart suspend = DecideNextStart(q, 5000000000LL, q);
      check3(suspend.dropped > 900 && suspend.start_ns == 5000000000LL + q,
             "F44 suspend/debugger gap resyncs, never bursts");
      check3(!PumpStuck(1999, false) && PumpStuck(2000, false) &&
                 !PumpStuck(60000, true),
             "F44 stuck callback named once at 2 s in flight");
      check3(ShouldLogXmaCall(1) && ShouldLogXmaCall(8) &&
                 !ShouldLogXmaCall(9) && ShouldLogXmaCall(10000) &&
                 ShouldLogXmaCall(100000) && !ShouldLogXmaCall(110000) &&
                 !ShouldLogXmaCall(1000000),
             "F44 XMA stub log cadence bounded under a poll spin");
    }

    // ---- F45: XAM overlapped completion (save/profile/content) ----
    // The trace pass stamped nothing, guessed the overlapped block,
    // read hEvent at +16 (the completion routine; event is +12), never
    // saw the stack-carried overlapped of ReadProfileSettings /
    // MessageBoxUI, and never re-read the block after return, so a
    // pending-forever completion looked exactly like a completed one.
    // Pure logic in src/tw2_real_fix.h, used by tw2_import_overrides.cpp.
    {
      using namespace tw2_real_fix;
      check3(kXamErrorIoPending == 997 && kXamErrorIoIncomplete == 996,
             "F45 XAM pending marker is 997, not STATUS_PENDING 0x103");
      check3(kXamOverlappedEventOffset == 12 &&
                 kXamOverlappedRoutineOffset == 16 &&
                 kXamOverlappedExtendedErrorOffset == 24,
             "F45 XAM_OVERLAPPED layout: event +12, routine +16, extended +24");
      check3(XamStackArgOffset(8) == 0x54 && XamStackArgOffset(9) == 0x5C,
             "F45 9th argument (overlapped) read from guest stack r1+0x54");
      check3(ClassifyXamCompletion(false, 0, 0) == XamCompletion::kNoOverlapped,
             "F45 synchronous shape: no overlapped, nothing to complete");
      check3(ClassifyXamCompletion(true, 997, 997) ==
                 XamCompletion::kPendingDeferred,
             "F45 return 997 + block 997: deferred, register and watch");
      check3(ClassifyXamCompletion(true, 997, 0) ==
                 XamCompletion::kCompletedImmediate,
             "F45 return 997 + block final: SDK completed immediately");
      check3(ClassifyXamCompletion(true, 0, 0) ==
                 XamCompletion::kCompletedBySdk &&
                 ClassifyXamCompletion(true, 259, 259) ==
                     XamCompletion::kCompletedBySdk,
             "F45 final return + block written: SDK completed it");
      check3(ClassifyXamCompletion(true, 0, 997) ==
                 XamCompletion::kRepairFinal,
             "F45 stub success 0 + stamp untouched: repair completion");
      check3(ClassifyXamCompletion(true, 1168, 997) ==
                 XamCompletion::kRepairFinal,
             "F45 final error + stamp untouched: repair result word");
      check3(XamRepairSignalsEvent(0, 0xF8000018u) &&
                 !XamRepairSignalsEvent(1168, 0xF8000018u) &&
                 !XamRepairSignalsEvent(0, 0),
             "F45 repair signals event on success only, never on error");
      check3(!XamPendingShouldLog(4999, -1) && XamPendingShouldLog(5000, -1) &&
                 !XamPendingShouldLog(20000, 5000) &&
                 XamPendingShouldLog(35000, 5000),
             "F45 still-pending line at 5 s, then every 30 s");
    }

    // ---- F12/F15: exp-bias feedback-decay hypothesis (build 566 census) ----
    // Census chain: BEA-like draw into HDR 1E40 (ColorInfo 00430000, nibble 3
    // Fmt2_10_10_10_Float, exp_bias +4) -> resolve flags F0000000 into fmt26
    // dest -> C14B-like tonemap draw into final (nibble 0, bias 0) -> resolve
    // flags 0 into fmt6 feedback texture -> next frame's BEA samples it.
    // Xenos semantics: store oC *= 2^+4, resolve *= 2^(flags>>26) with
    // F0000000 = D3DRESOLVE_EXPONENTBIAS(-4), fetch exp_adjust 0: net 2^0.
    // If the audit's decay reading were right (resolve bias dropped = 0 on
    // console), colour would fall 16x/frame to RGB ~0, alpha 255. This
    // fixture runs the real draw/resolve path x3 frames from a known colour
    // and asserts which signature the current renderer produces; F15 then
    // separates the one real gap (fmt26 fixed-point clamp) from decay.
    {
      check3(ColorExpBiasFromColorInfo(0x00430000u) == 4, "F15 store exp_bias +4 from ColorInfo");
      check3(ResolveExpBiasFromFlags(0xF0000000u) == -4,
             "F15 resolve flags F0000000 decode to exp bias -4");
      check3(ExpBiasNetExponent(0x00430000u, 0xF0000000u, 0) == 0,
             "F15 net exponent store+resolve+fetch == 0 (biases cancel)");
      check3(ResolveExpBiasFromFlags(0u) == 0 && ResolveExpBiasFromFlags(1u) == 0 &&
                 ResolveExpBiasFromFlags(4u) == 0,
             "F15 feedback/depth resolve flags carry no exp bias");

      // HDR surface object: census shape, distinct EDRAM base 0x100 so its
      // host target cannot alias the final surface's (base 0, fmt20).
      constexpr uint32_t kHdrSurfaceVa = 0x08014000;
      put32(kHdrSurfaceVa + 0x00, 0x100000 | 4);
      put32(kHdrSurfaceVa + 0x04, 1);
      put32(kHdrSurfaceVa + 0x18, 1280);
      put32(kHdrSurfaceVa + 0x1C, 0x00430100u);  // nibble 3, exp_bias +4, base 0x100
      put32(kHdrSurfaceVa + 0x20, 0);
      put32(kHdrSurfaceVa + 0x24, ((1279u) << 18) | (719u << 3));
      put32(kHdrSurfaceVa + 0x28, 0x1A2201BFu);  // census guest_fmt for 1E40
      put32(kHdrSurfaceVa + 0x2C, 0);

      auto make_tex1280 = [&](uint32_t va, uint32_t data_va, uint32_t fmt) {
        put32(va + 0x00, 0x100000 | 3);
        put32(va + 0x04, 1);
        put32(va + 0x1C + 0, 2 | (2u << 10) | (2u << 13) | (2u << 16) | (40u << 22));
        put32(va + 0x1C + 4, fmt | (data_va & ~0xFFFu));  // endian 0, base
        put32(va + 0x1C + 8, 1279u | (719u << 13));
        put32(va + 0x1C + 12, (0x688u << 1) | (1u << 19) | (1u << 21) | (2u << 23));
        put32(va + 0x1C + 16, 0);
        put32(va + 0x1C + 20, 1u << 9);
        return va;
      };
      constexpr uint32_t kFmt26TexVa = 0x08015000, kFmt26Data = 0x08400000;
      constexpr uint32_t kFeedbackTexVa = 0x08016000, kFeedbackData = 0x08C00000;
      make_tex1280(kFmt26TexVa, kFmt26Data, 26);
      make_tex1280(kFeedbackTexVa, kFeedbackData, 6);
      // Known colour seed in the feedback texture, guest fmt6 bytes B,G,R,A
      // (0.5, 0.25, 0.125, 1); the fmt6 lane order swaps R/B through the
      // chain, so scan-out reads ~(32, 64, 128, 255) (run 31 measured
      // 31.8,63.6,127.3 stable all 3 frames, scan-out alpha 255;
      // frame-content alpha harvest is capped at seq 120, hence no rt_alpha
      // assert here).
      for (uint32_t i = 0; i < 1280u * 720u; ++i) {
        guest[kFeedbackData + i * 4 + 0] = 32;
        guest[kFeedbackData + i * 4 + 1] = 64;
        guest[kFeedbackData + i * 4 + 2] = 128;
        guest[kFeedbackData + i * 4 + 3] = 255;
      }

      auto draw_only = [&](uint8_t *snap, const char *label) {
        std::lock_guard lock(s.mutex);
        const float clear[4] = {0, 0, 0, 1};
        ClearStateLocked(snap, 0x1, nullptr, clear, 1.0f, 0);
        DrawCall call;
        call.primitive = 4;
        call.count = 6;
        const bool drew = DrawStateLocked(snap, call);
        FlushVertexFillsLocked();
        FlushTextureFillsLocked();
        check3(drew, label);
      };
      auto resolve_only = [&](uint8_t *snap, uint32_t flags, uint32_t dest_va) {
        std::lock_guard lock(s.mutex);
        ResolveStateLocked(snap, flags, nullptr, dest_va, nullptr, 0, 0, 0, 0, nullptr, 1.0f, 0);
      };
      auto read_surface = [&](uint32_t surface_va, const char *label) {
        PresentImage image;
        {
          std::lock_guard lock(s.mutex);
          HostSurface *surface = GetHostSurfaceLocked(surface_va);
          check3(surface && surface->texture, "F12 host surface for readback");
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
            image.primary.guest_va = surface_va;
            image.primary.generation = surface->generation;
            image.primary.writes = surface->writes;
            image.primary.samples = 1;
            image.primary.kind = PresentTargetKind::kDirectRt;
          }
        }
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
        std::printf("TIER3 %s mean=%.1f,%.1f,%.1f rt_alpha=%.1f max_rgb=%u\n", label, m.r, m.g,
                    m.b, m.a, m.max_rgb);
        return m;
      };

      // F12: three feedback frames through the real chain. Tonemap-like
      // composite is identity (tex PS verbatim, as 1483's oC0 is): any
      // per-frame multiplicative loss compounds visibly, 16x/frame decay
      // would read ~(0,0,0) by frame 3 with alpha still 255.
      cur_decl_va = decl_va;
      cur_vs_va = vs_va;
      cur_vb_va = kVbVa;
      cur_stride = 32;
      cur_mask = 0xF;
      for (int iter = 1; iter <= 3; ++iter) {
        char label[72];
        cur_surface_va = kHdrSurfaceVa;
        cur_tex_va = kFeedbackTexVa;
        std::snprintf(label, sizeof(label), "F12 frame %d BEA-like draw into HDR bias+4", iter);
        draw_only(make_snapshot(ps_tex_va, 0x00010001, true), label);
        resolve_only(make_snapshot(ps_tex_va, 0x00010001, true), 0xF0000000u, kFmt26TexVa);
        cur_surface_va = kSurfaceVa;
        cur_tex_va = kFmt26TexVa;
        std::snprintf(label, sizeof(label), "F12 frame %d tonemap-like draw into final", iter);
        draw_only(make_snapshot(ps_tex_va, 0x00010001, true), label);
        resolve_only(make_snapshot(ps_tex_va, 0x00010001, true), 0u, kFeedbackTexVa);
        std::snprintf(label, sizeof(label), "F12 frame %d final", iter);
        Mean m = read_surface(kSurfaceVa, label);
        std::snprintf(label, sizeof(label), "F12 frame %d colour held (no 16x/frame decay)", iter);
        check3(Near(m.r, 32) && Near(m.g, 64) && Near(m.b, 128) && m.max_rgb >= 120, label);
      }

      // F15: resolve conversion. Known HDR value 4.0 written by const PS
      // into the bias+4 target, resolved flags F0000000 into the fmt26
      // (16_16_16_16 unorm) dest, then sampled x0.25 COLOR tint into final.
      // Guest semantics: store 4*16, resolve /16, unorm clamp -> 1.0, tint
      // -> 0.25 -> ~64. A float copy with no conversion samples 4.0, tint
      // -> 1.0 -> ~255: brighter, never blacker. Red here convicts the
      // missing clamp only; it cannot explain RGB 0.
      cur_surface_va = kHdrSurfaceVa;
      cur_ps_const[0] = cur_ps_const[1] = cur_ps_const[2] = 4.0f;
      cur_ps_const[3] = 1.0f;
      draw_only(make_snapshot(ps_const_va, 0x00010001, false), "F15 const 4.0 into HDR bias+4");
      cur_ps_const[0] = 1.0f; cur_ps_const[1] = 0.0f;
      cur_ps_const[2] = 1.0f; cur_ps_const[3] = 1.0f;
      resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0xF0000000u, kFmt26TexVa);
      cur_surface_va = kSurfaceVa;
      {
        Mean m = run_case("F15 fmt26 sample x0.25 tint", make_decl(kD3dColorType, 24),
                          make_vb(0x0803F000, 24, 24, 0xFF404040u), 24, kFmt26TexVa, 0x00010001);
        check3(Near(m.r, 64) && Near(m.g, 64) && Near(m.b, 64),
               "F15 fmt26 unorm clamp: HDR 4.0 resolves to 1.0 (x0.25 tint = 64)");
      }
      // Opt-out control: tw2-no-exp-bias.txt gates exactly this conversion;
      // with it set the raw float copy returns (4.0 x0.25 tint = ~255).
      setenv("TW2_FLAG_tw2_no_exp_bias_txt", "1", 1);
      cur_surface_va = kHdrSurfaceVa;
      cur_ps_const[0] = cur_ps_const[1] = cur_ps_const[2] = 4.0f;
      cur_ps_const[3] = 1.0f;
      draw_only(make_snapshot(ps_const_va, 0x00010001, false), "F15 opt-out const 4.0 into HDR");
      cur_ps_const[0] = 1.0f; cur_ps_const[1] = 0.0f;
      cur_ps_const[2] = 1.0f; cur_ps_const[3] = 1.0f;
      resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0xF0000000u, kFmt26TexVa);
      cur_surface_va = kSurfaceVa;
      {
        Mean m = run_case("F15 opt-out raw copy x0.25 tint", make_decl(kD3dColorType, 24),
                          make_vb(0x0803F000, 24, 24, 0xFF404040u), 24, kFmt26TexVa, 0x00010001);
        check3(Near(m.r, 255) && Near(m.g, 255) && Near(m.b, 255),
               "F15 opt-out flag restores raw float copy (no clamp)");
      }
      unsetenv("TW2_FLAG_tw2_no_exp_bias_txt");
      cur_surface_va = kSurfaceVa;
      // ---- F14/F14b/F13: alias + host-content + PS constants ----
      // Census 1483 binds: three VAs, one base page, fmt6 1280x672,
      // swz 60A, sign 0000, mips 0..0, exp 0/-1/-2, one desc_slot/gen.
      // SameData identity is dword1+dword2+dimension only, so pitch/
      // sign/swizzle/exp/mip are not in alias identity. This fixture
      // separates what is applied per bind anyway (exp in the texture
      // word, swizzle via SlotForSwizzle) from what collapses (pitch/
      // sign/mip layout and guest-vs-resolve content), then proves
      // resolve-dest host content lands and is sampled next draw, and
      // PS constant upload/indexed/literal/reuse behaviour.
      {
        cur_decl_va = decl_va;
        cur_vs_va = vs_va;
        cur_vb_va = kVbVa;
        cur_stride = 32;
        cur_mask = 0xF;
        auto draw_const = [&](uint32_t surface_va, float r, float g, float b, const char *label) {
          cur_surface_va = surface_va;
          cur_ps_const[0] = r; cur_ps_const[1] = g; cur_ps_const[2] = b; cur_ps_const[3] = 1.0f;
          draw_only(make_snapshot(ps_const_va, 0x00010001, false), label);
          cur_ps_const[0] = 1.0f; cur_ps_const[1] = 0.0f;
          cur_ps_const[2] = 1.0f; cur_ps_const[3] = 1.0f;
        };
        auto sample_tex = [&](uint32_t tex_va, const char *label) {
          cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa; cur_stride = 32;
          cur_surface_va = kSurfaceVa; cur_tex_va = tex_va;
          Mean m = draw_and_read(make_snapshot(ps_tex_va, 0x00010001, true), label);
          std::printf("TIER3 %s mean=%.1f,%.1f,%.1f max_rgb=%u\n", label, m.r, m.g, m.b, m.max_rgb);
          return m;
        };
        // Texture header over a chosen data page with chosen exp/swizzle
        // and optional pitch/sign/mip divergence. Returns fetch dwords.
        auto make_alias_tex = [&](uint32_t va, uint32_t data_va, uint32_t fmt, int exp_adjust,
                                  uint32_t swizzle, uint32_t pitch_texels, uint32_t sign_bits,
                                  uint32_t max_mip, uint32_t mip_data_va, uint32_t fetch_out[6]) {
          fetch_out[0] = 2 | (sign_bits << 2) | (2u << 10) | (2u << 13) | (2u << 16) |
                         ((pitch_texels / 32u) << 22);
          fetch_out[1] = fmt | (data_va & ~0xFFFu);
          fetch_out[2] = 1279u | (719u << 13);
          fetch_out[3] = (swizzle << 1) | (uint32_t(exp_adjust & 0x3F) << 13) | (1u << 19) |
                         (1u << 21) | (2u << 23);
          fetch_out[4] = max_mip << 6;
          fetch_out[5] = (1u << 9) | (mip_data_va & ~0xFFFu);
          put32(va + 0x00, 0x100000 | 3);
          put32(va + 0x04, 1);
          for (uint32_t i = 0; i < 6; ++i)
            put32(va + 0x1C + i * 4, fetch_out[i]);
          return va;
        };
        constexpr uint32_t kAliasData = 0x09000000;
        constexpr uint32_t kAliasVa0 = 0x08017000, kAliasVa1 = 0x08018000, kAliasVa2 = 0x08019000;
        constexpr uint32_t kAliasVaSwz = 0x0801A000, kAliasVaPitch = 0x0801B000;
        constexpr uint32_t kAliasVaSign = 0x0801C000, kAliasVaMip = 0x0801D000;
        uint32_t fetch0[6], fetch1[6], fetch2[6], fetch_swz[6], fetch_pitch[6], fetch_sign[6],
            fetch_mip[6];
        make_alias_tex(kAliasVa0, kAliasData, 6, 0, 0x60A, 1280, 0, 0, 0, fetch0);
        make_alias_tex(kAliasVa1, kAliasData, 6, -1, 0x60A, 1280, 0, 0, 0, fetch1);
        make_alias_tex(kAliasVa2, kAliasData, 6, -2, 0x60A, 1280, 0, 0, 0, fetch2);
        make_alias_tex(kAliasVaSwz, kAliasData, 6, 0, 0x688, 1280, 0, 0, 0, fetch_swz);
        make_alias_tex(kAliasVaPitch, kAliasData, 6, 0, 0x60A, 640, 0, 0, 0, fetch_pitch);
        make_alias_tex(kAliasVaSign, kAliasData, 6, 0, 0x60A, 1280, 0xFF, 0, 0, fetch_sign);
        make_alias_tex(kAliasVaMip, kAliasData, 6, 0, 0x60A, 1280, 0, 1, 0x0B000000, fetch_mip);
        // Distinct guest content over the alias page: green (bytes
        // B,G,R,A). If guest content were sampled at exp -1 the result
        // would be (0,128,0); the resolve below must win instead.
        for (uint32_t i = 0; i < 1280u * 720u; ++i) {
          guest[kAliasData + i * 4 + 0] = 0;
          guest[kAliasData + i * 4 + 1] = 255;
          guest[kAliasData + i * 4 + 2] = 0;
          guest[kAliasData + i * 4 + 3] = 255;
        }
        // Bind the exp -1 VA before any resolve: creates its host
        // texture from guest bytes (the stale-slot shape). Then resolve
        // known colour (1, 0.5, 0.25) into the exp 0 VA.
        {
          Mean m = sample_tex(kAliasVa1, "F14 pre-resolve guest bind exp-1");
          check3(m.g > 100 && m.r < 40 && m.b < 40,
                 "F14 pre-resolve bind samples guest green x2^-1");
        }
        draw_const(kSurfaceVa, 1.0f, 0.5f, 0.25f, "F14 const colour into final");
        cur_surface_va = kSurfaceVa;
        resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kAliasVa0);
        // Descriptor identity: three exp binds collapse to one slot/gen,
        // gpu_written, eff_swizzle 60A; swizzle variant gets its own
        // eff_swizzle; pitch/sign/mip variants still collapse.
        {
          TextureBinding b0, b1, b2, bswz, bpitch, bsign, bmip;
          {
            std::lock_guard lock(s.mutex);
            auto bind = [&](uint32_t va, const uint32_t words[6]) {
              TextureFetch fetch;
              for (uint32_t i = 0; i < 6; ++i) fetch.dword[i] = words[i];
              return BindTextureLocked(va, fetch, nullptr);
            };
            b0 = bind(kAliasVa0, fetch0);
            b1 = bind(kAliasVa1, fetch1);
            b2 = bind(kAliasVa2, fetch2);
            bswz = bind(kAliasVaSwz, fetch_swz);
            bpitch = bind(kAliasVaPitch, fetch_pitch);
            bsign = bind(kAliasVaSign, fetch_sign);
            bmip = bind(kAliasVaMip, fetch_mip);
          }
          std::printf("TIER3 F14 slots exp0=%u exp-1=%u exp-2=%u swz688=%u pitch=%u sign=%u mip=%u "
                      "gen=%016llX gpu=%d%d%d eff_swz=%03X/%03X\n",
                      b0.slot, b1.slot, b2.slot, bswz.slot, bpitch.slot, bsign.slot, bmip.slot,
                      (unsigned long long)b0.census_gen, b0.gpu_written ? 1 : 0,
                      b1.gpu_written ? 1 : 0, b2.gpu_written ? 1 : 0, b0.eff_swizzle,
                      bswz.eff_swizzle);
          check3(b0.slot == b1.slot && b1.slot == b2.slot && b0.census_gen == b1.census_gen &&
                     b1.census_gen == b2.census_gen && b0.gpu_written && b1.gpu_written &&
                     b2.gpu_written && b0.eff_swizzle == 0x60A && b1.eff_swizzle == 0x60A &&
                     b2.eff_swizzle == 0x60A,
                 "F14 exp0/-1/-2 one slot/gen gpu_written (1483 shape)");
          check3(bswz.eff_swizzle == 0x688 && bswz.census_gen == b0.census_gen,
                 "F14 swizzle variant: own eff_swizzle, same content gen");
          check3(bpitch.slot == b0.slot && bsign.slot == b0.slot && bmip.slot == b0.slot &&
                     bpitch.census_gen == b0.census_gen && bsign.census_gen == b0.census_gen &&
                     bmip.census_gen == b0.census_gen,
                 "F14 pitch/sign/mip not in alias identity (collapse proven)");
        }
        // Each fetch returns the resolved content x2^exp. Swizzle 60A
        // (zyxw, the census bind) is identity on a resolve destination:
        // the host view's red/blue swap compensates it, so resolved
        // (255,128,64) reads back verbatim at exp 0 (run 35 measured
        // 255.0,127.3,63.6); the 688 variant swaps R/B instead.
        {
          Mean m = sample_tex(kAliasVa0, "F14 sample exp0");
          check3(Near(m.r, 255) && Near(m.g, 128) && Near(m.b, 64),
                 "F14 exp0 fetch = resolved colour (60A identity on resolve dest)");
        }
        {
          Mean m = sample_tex(kAliasVa1, "F14 sample exp-1");
          check3(Near(m.r, 128) && Near(m.g, 64) && Near(m.b, 32),
                 "F14 exp-1 fetch = resolved x2^-1 (not guest green, not stale)");
        }
        {
          Mean m = sample_tex(kAliasVa2, "F14 sample exp-2");
          check3(Near(m.r, 64) && Near(m.g, 32) && Near(m.b, 16),
                 "F14 exp-2 fetch = resolved x2^-2");
        }
        {
          Mean m = sample_tex(kAliasVaSwz, "F14 sample swz688");
          check3(Near(m.r, 64) && Near(m.g, 128) && Near(m.b, 255),
                 "F14 swizzle 688 fetch swaps R/B (swizzle applied per bind)");
        }
        {
          Mean m = sample_tex(kAliasVaPitch, "F14 sample pitch640");
          check3(Near(m.r, 255) && Near(m.g, 128) && Near(m.b, 64),
                 "F14 pitch variant samples resolve layout (pitch collapsed)");
        }

        // ---- F14b: resolve-dest host content, next-draw sampling ----
        // 1DF0 shape: HDR bias+4 -> resolve F0000000 -> fmt26 -> sample
        // next draw. Bind/sample before the resolve (guest zero), then
        // resolve colour A, sample, resolve colour B, sample: stale or
        // never-landed content reads as the previous colour or black.
        constexpr uint32_t kFmt26bVa = 0x0801E000, kFmt26bData = 0x09800000;
        constexpr uint32_t kFmt6bVa = 0x0801F000, kFmt6bData = 0x0A000000;
        uint32_t fetch_fmt26b[6], fetch_fmt6b[6];
        make_alias_tex(kFmt26bVa, kFmt26bData, 26, 0, 0x688, 1280, 0, 0, 0, fetch_fmt26b);
        make_alias_tex(kFmt6bVa, kFmt6bData, 6, 0, 0x688, 1280, 0, 0, 0, fetch_fmt6b);
        {
          Mean m = sample_tex(kFmt26bVa, "F14b fmt26 pre-resolve sample");
          check3(m.r < 40 && m.g < 40 && m.b < 40,
                 "F14b fmt26 before resolve is black/guest (control)");
        }
        draw_const(kHdrSurfaceVa, 1.0f, 0.5f, 0.25f, "F14b const A into HDR");
        cur_surface_va = kHdrSurfaceVa;
        resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0xF0000000u, kFmt26bVa);
        {
          Mean m = sample_tex(kFmt26bVa, "F14b fmt26 sample next draw A");
          check3(Near(m.r, 255) && Near(m.g, 128) && Near(m.b, 64),
                 "F14b resolve into fmt26 landed, sampled next draw = A");
        }
        // Identical resolve again (resolve-skip shape), then colour B:
        // the sample must track B, proving no stale/skip freeze.
        cur_surface_va = kHdrSurfaceVa;
        resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0xF0000000u, kFmt26bVa);
        draw_const(kHdrSurfaceVa, 0.25f, 0.5f, 1.0f, "F14b const B into HDR");
        cur_surface_va = kHdrSurfaceVa;
        resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0xF0000000u, kFmt26bVa);
        {
          Mean m = sample_tex(kFmt26bVa, "F14b fmt26 sample next draw B");
          check3(Near(m.r, 64) && Near(m.g, 128) && Near(m.b, 255),
                 "F14b second resolve B sampled next draw (not stale A)");
        }
        // Journal timing: sample again after presents (descriptor copy
        // flips + replay in draw_and_read), content must persist.
        {
          Mean m = sample_tex(kFmt26bVa, "F14b fmt26 sample after presents");
          check3(Near(m.r, 64) && Near(m.g, 128) && Near(m.b, 255),
                 "F14b fmt26 content persists across journal replay");
        }
        // 21E0 shape: fmt6 dest, guest bytes written after the resolve
        // (CPU/movie-style) must not replace gpu_written content; a
        // fresh resolve must.
        draw_const(kSurfaceVa, 0.5f, 0.25f, 1.0f, "F14b const C into final");
        cur_surface_va = kSurfaceVa;
        resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kFmt6bVa);
        {
          Mean m = sample_tex(kFmt6bVa, "F14b fmt6 sample next draw C");
          check3(Near(m.r, 128) && Near(m.g, 64) && Near(m.b, 255),
                 "F14b resolve into fmt6 landed, sampled next draw = C");
        }
        for (uint32_t i = 0; i < 1280u * 720u; ++i) {
          guest[kFmt6bData + i * 4 + 0] = 0;
          guest[kFmt6bData + i * 4 + 1] = 255;
          guest[kFmt6bData + i * 4 + 2] = 0;
          guest[kFmt6bData + i * 4 + 3] = 255;
        }
        {
          Mean m = sample_tex(kFmt6bVa, "F14b fmt6 sample after guest write");
          check3(Near(m.r, 128) && Near(m.g, 64) && Near(m.b, 255),
                 "F14b gpu_written content wins over guest write (stale-by-design)");
        }
        draw_const(kSurfaceVa, 1.0f, 0.5f, 0.25f, "F14b const D into final");
        cur_surface_va = kSurfaceVa;
        resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kFmt6bVa);
        {
          Mean m = sample_tex(kFmt6bVa, "F14b fmt6 sample next draw D");
          check3(Near(m.r, 255) && Near(m.g, 128) && Near(m.b, 64),
                 "F14b fresh resolve D replaces gpu_written content");
        }

        // ---- F13: PS constants indexed / reuse / literal ----
        // Synthetic PS containers: mov oC0, cN (max cN,cN); indexed:
        // maxa r1, c0 (a0 = floor(c0.w+0.5)); mov oC0, c[base+a0]
        // relative (read mask all 256, the BEA shape); literal: c51
        // definition with low-mantissa-bit values (cbuf literal path).
        auto make_ps = [&](uint32_t va, const uint32_t *alu, uint32_t alu_count,
                           int literal_reg, const float literal_value[4]) {
          const uint32_t code_words = 3 + alu_count * 3;
          const uint32_t def_words = literal_reg >= 0 ? 9 : 0;
          const uint32_t virt_words = 18 + def_words;
          const uint32_t phys_words = code_words + (literal_reg >= 0 ? 4 : 0);
          uint32_t w = 0;
          auto put = [&](uint32_t v) { put32(va + (w++) * 4, v); };
          put(0x102A1100); put(virt_words * 4); put(phys_words * 4);
          put(0); put(0); put(literal_reg >= 0 ? 72 : 0); put(36); put(0); put(0);
          put(0); put(code_words * 4); put(0); put(0); put(0); put(0x20); put(0); put(1); put(0x50);
          if (literal_reg >= 0) {
            put(0); put(0); put(0); put(0); put(def_words * 4);
            put((uint32_t(256 + literal_reg) << 16) | 4);
            put(code_words * 4);  // physicalOffset of literal values
            put(0); put(0);
          }
          put(1 | (alu_count << 12)); put(0x2000); put(0);
          for (uint32_t i = 0; i < alu_count * 3; ++i) put(alu[i]);
          if (literal_reg >= 0)
            for (uint32_t i = 0; i < 4; ++i) putf(va + (w++) * 4, literal_value[i]);
          std::lock_guard lock(s.mutex);
          return CreateShaderRecordForHost(guest + va, true);
        };
        auto alu_mov_const = [&](uint32_t reg, bool relative, uint32_t out[3]) {
          out[0] = 0xC80F8000;
          out[1] = relative ? 0x70000000u : 0u;  // const0+const1 relative, a0
          out[2] = 0x22000000u | (reg << 16) | (reg << 8);
        };
        uint32_t alu_one[3], alu_two[6];
        alu_mov_const(50, false, alu_one);
        const uint32_t ps_c50_va = make_ps(0x08006000, alu_one, 1, -1, nullptr);
        alu_mov_const(51, false, alu_one);
        const uint32_t ps_c51_va = make_ps(0x08007000, alu_one, 1, -1, nullptr);
        alu_mov_const(66, false, alu_one);
        const uint32_t ps_c66_va = make_ps(0x08008000, alu_one, 1, -1, nullptr);
        // Indexed: maxa r1, c0 ; mov oC0, c[48+a0]
        alu_two[0] = 0xC80F0001; alu_two[1] = 0; alu_two[2] = 0x3D000000;
        alu_mov_const(48, true, alu_two + 3);
        const uint32_t ps_indexed_va = make_ps(0x08009000, alu_two, 2, -1, nullptr);
        const float literal_value[4] = {0.500123f, 0.250123f, 0.125123f, 1.000123f};
        alu_mov_const(51, false, alu_one);
        const uint32_t ps_literal_va = make_ps(0x0800A000, alu_one, 1, 51, literal_value);
        std::printf("TIER3 F13 shader vas c50=%08X c51=%08X c66=%08X indexed=%08X literal=%08X\n",
                    ps_c50_va, ps_c51_va, ps_c66_va, ps_indexed_va, ps_literal_va);
        check3(ps_c50_va && ps_c51_va && ps_c66_va && ps_indexed_va && ps_literal_va,
               "F13 PS records created (translated)");
        auto set_ps = [&](uint8_t *snap, uint32_t reg, float r, float g, float b, float a) {
          const float v[4] = {r, g, b, a};
          for (uint32_t i = 0; i < 4; ++i) {
            uint32_t bits;
            std::memcpy(&bits, &v[i], 4);
            const uint32_t off = 0x480 + 0x1300 + reg * 16 + i * 4;
            snap[off] = uint8_t(bits >> 24); snap[off + 1] = uint8_t(bits >> 16);
            snap[off + 2] = uint8_t(bits >> 8); snap[off + 3] = uint8_t(bits);
          }
        };
        auto draw_ps = [&](uint32_t ps_va, const char *label) {
          cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa; cur_stride = 32;
          cur_surface_va = kSurfaceVa;
          return make_snapshot(ps_va, 0x00010001, false);
        };
        // Known constants in the C14B/BEA register range plus poison in
        // the literal register's group neighbours.
        {
          uint8_t *snap = draw_ps(ps_c50_va, "F13 c50");
          set_ps(snap, 50, 1.0f, 0.5f, 0.25f, 1.0f);
          set_ps(snap, 51, 0.0f, 1.0f, 0.0f, 1.0f);  // poison green
          Mean m = draw_and_read(snap, "F13 mov oC0 c50");
          check3(Near(m.r, 255) && Near(m.g, 128) && Near(m.b, 64),
                 "F13 c50 uploaded value reaches PS");
        }
        {
          // Same shader, changed constant: reuse-cache must not serve
          // the stale upload.
          uint8_t *snap = draw_ps(ps_c50_va, "F13 c50 changed");
          set_ps(snap, 50, 0.25f, 0.5f, 1.0f, 1.0f);
          set_ps(snap, 51, 0.0f, 1.0f, 0.0f, 1.0f);
          Mean m = draw_and_read(snap, "F13 mov oC0 c50 changed");
          check3(Near(m.r, 64) && Near(m.g, 128) && Near(m.b, 255),
                 "F13 reuse-cache tracks changed c50");
        }
        {
          // Same group (48-51), register the previous shader did not
          // read: group-valid reuse must still compare c51.
          uint8_t *snap = draw_ps(ps_c51_va, "F13 c51");
          set_ps(snap, 50, 0.25f, 0.5f, 1.0f, 1.0f);
          set_ps(snap, 51, 0.5f, 0.25f, 0.125f, 1.0f);
          Mean m = draw_and_read(snap, "F13 mov oC0 c51");
          check3(Near(m.r, 128) && Near(m.g, 64) && Near(m.b, 32),
                 "F13 c51 in reused group is guest value, not poison");
        }
        {
          uint8_t *snap = draw_ps(ps_c66_va, "F13 c66");
          set_ps(snap, 66, 0.125f, 0.5f, 1.0f, 1.0f);
          Mean m = draw_and_read(snap, "F13 mov oC0 c66");
          check3(Near(m.r, 32) && Near(m.g, 128) && Near(m.b, 255),
                 "F13 c66 (C14B range) uploaded value reaches PS");
        }
        // Indexed reads: a0 selects c50, c66, c255, c256 (zero reg).
        for (uint32_t index : {2u, 18u, 207u, 208u}) {
          uint8_t *snap = draw_ps(ps_indexed_va, "F13 indexed");
          set_ps(snap, 0, 0, 0, 0, float(index));
          set_ps(snap, 50, 1.0f, 0.5f, 0.25f, 1.0f);
          set_ps(snap, 66, 0.125f, 0.5f, 1.0f, 1.0f);
          set_ps(snap, 255, 0.5f, 1.0f, 0.25f, 1.0f);
          char label[64];
          std::snprintf(label, sizeof(label), "F13 indexed c[48+%u]", index);
          Mean m = draw_and_read(snap, label);
          char what[80];
          std::snprintf(what, sizeof(what), "F13 indexed read c%u value", 48 + index);
          if (index == 2)
            check3(Near(m.r, 255) && Near(m.g, 128) && Near(m.b, 64), what);
          else if (index == 18)
            check3(Near(m.r, 32) && Near(m.g, 128) && Near(m.b, 255), what);
          else if (index == 207)
            check3(Near(m.r, 128) && Near(m.g, 255) && Near(m.b, 64), what);
          else
            check3(m.r < 40 && m.g < 40 && m.b < 40, "F13 indexed c256 zero register");
        }
        {
          // Indexed with changed c50: all-256 upload reuse compare.
          uint8_t *snap = draw_ps(ps_indexed_va, "F13 indexed changed");
          set_ps(snap, 0, 0, 0, 0, 2.0f);
          set_ps(snap, 50, 0.25f, 1.0f, 0.5f, 1.0f);
          Mean m = draw_and_read(snap, "F13 indexed c50 changed");
          check3(Near(m.r, 64) && Near(m.g, 255) && Near(m.b, 128),
                 "F13 indexed upload tracks changed register");
        }
        {
          // Literal c51 over poison guest c51, after uploads that held
          // the group: literal must win, not reuse-cache poison.
          uint8_t *snap = draw_ps(ps_literal_va, "F13 literal");
          set_ps(snap, 50, 0.25f, 1.0f, 0.5f, 1.0f);
          set_ps(snap, 51, 0.0f, 1.0f, 0.0f, 1.0f);  // poison green
          Mean m = draw_and_read(snap, "F13 literal c51");
          check3(Near(m.r, 128) && Near(m.g, 64) && Near(m.b, 32),
                 "F13 literal c51 value, not guest poison");
        }
        {
          // Indexed read of c51 after the literal upload: guest value
          // must replace the literal in the UBO (valid cleared).
          uint8_t *snap = draw_ps(ps_indexed_va, "F13 indexed after literal");
          set_ps(snap, 0, 0, 0, 0, 3.0f);
          set_ps(snap, 51, 1.0f, 0.25f, 0.5f, 1.0f);
          Mean m = draw_and_read(snap, "F13 indexed c51 after literal");
          check3(Near(m.r, 255) && Near(m.g, 64) && Near(m.b, 128),
                 "F13 indexed c51 after literal = guest value");
        }
        {
          // Literal again after the indexed upload overwrote its reg.
          uint8_t *snap = draw_ps(ps_literal_va, "F13 literal again");
          set_ps(snap, 51, 0.0f, 1.0f, 0.0f, 1.0f);
          Mean m = draw_and_read(snap, "F13 literal c51 again");
          check3(Near(m.r, 128) && Near(m.g, 64) && Near(m.b, 32),
                 "F13 literal c51 restored after indexed upload");
        }
        // ---- F16: 28C0 shape (1x1 fmt24 gpu_written) + B28B fmt2 ----
        {
          constexpr uint32_t kFmt24Va = 0x0800C000, kFmt24Data = 0x0A800000;
          constexpr uint32_t kFmt24SmallVa = 0x0800D000, kFmt24SmallData = 0x0B800000;
          uint32_t fetch_fmt24[6], fetch_fmt24_small[6];
          make_alias_tex(kFmt24Va, kFmt24Data, 24, 0, 0xA00, 1280, 0, 0, 0, fetch_fmt24);
          make_alias_tex(kFmt24SmallVa, kFmt24SmallData, 24, 0, 0xA00, 32, 0, 0, 0,
                         fetch_fmt24_small);
          put32(kFmt24SmallVa + 0x1C + 8, 0);  // 1x1
          {
            Mean m = sample_tex(kFmt24SmallVa, "F16 1x1 fmt24 pre-resolve sample");
            check3(m.r < 40 && m.g < 40 && m.b < 40,
                   "F16 1x1 fmt24 before resolve is black/guest (control)");
          }
          draw_const(kSurfaceVa, 0.5f, 0.25f, 1.0f, "F16 const into final");
          cur_surface_va = kSurfaceVa;
          resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kFmt24Va);
          cur_surface_va = kSurfaceVa;
          resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kFmt24SmallVa);
          {
            Mean m = sample_tex(kFmt24Va, "F16 fmt24 A00 sample");
            check3(Near(m.r, 128) && Near(m.g, 128) && Near(m.b, 128),
                   "F16 fmt24 resolve landed, A00 fetch = R grey");
          }
          {
            Mean m = sample_tex(kFmt24SmallVa, "F16 1x1 fmt24 sample");
            check3(Near(m.r, 128) && Near(m.g, 128) && Near(m.b, 128),
                   "F16 1x1 fmt24 (28C0 shape) resolve landed, sampled next draw");
          }
          // B28B shape: fmt2 (single channel) guest upload, swz 124
          // (000x alpha-only). A PS moving texel alpha into RGB proves
          // the host upload carries the guest bytes; identity swizzle
          // proves the channel itself.
          constexpr uint32_t kFmt2Va = 0x0800E000, kFmt2Data = 0x0C000000;
          constexpr uint32_t kFmt2IdVa = 0x0800F000;
          uint32_t fetch_fmt2[6], fetch_fmt2_id[6];
          make_alias_tex(kFmt2Va, kFmt2Data, 2, 0, 0x124, 1280, 0, 0, 0, fetch_fmt2);
          make_alias_tex(kFmt2IdVa, kFmt2Data, 2, 0, 0x688, 1280, 0, 0, 0, fetch_fmt2_id);
          for (uint32_t i = 0; i < 1280u * 720u; ++i)
            guest[kFmt2Data + i] = 200;
          static const uint32_t kPsTexAlpha[] = {
              0x102A1100,0x00000048,0x00000024,0,0,0,0x00000024,0,0,
              0,0x00000024,0,0,0,0x00000020,0,0x00000001,0x00000050,
              0x00012001,0x00002000,0x00000000,
              0x90001001,0x0FFFF688,0x00004000,
              0xC80F8000,0x001B1B00,0xE2010100};  // oC0 = r1.wwww
          uint32_t ps_texalpha_va = 0;
          {
            std::lock_guard lock(s.mutex);
            ps_texalpha_va =
                CreateShaderRecordForHost(container(kPsTexAlpha, 27, 0x0800B000), true);
          }
          check3(ps_texalpha_va != 0, "F16 tex-alpha PS record created");
          cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa; cur_stride = 32;
          cur_surface_va = kSurfaceVa; cur_tex_va = kFmt2Va;
          {
            Mean m = draw_and_read(make_snapshot(ps_texalpha_va, 0x00010001, true),
                                   "F16 fmt2 124 alpha-to-RGB");
            std::printf("TIER3 F16 fmt2 alpha mean=%.1f,%.1f,%.1f\n", m.r, m.g, m.b);
            check3(Near(m.r, 200) && Near(m.g, 200) && Near(m.b, 200),
                   "F16 fmt2 guest upload landed (alpha channel = 200)");
          }
          {
            Mean m = sample_tex(kFmt2IdVa, "F16 fmt2 identity sample");
            // Single-channel host view replicates R (run 37 measured
            // 200.3,198.9,198.9): identity fetch is grey, not R-only.
            check3(Near(m.r, 200) && Near(m.g, 200) && Near(m.b, 200),
                   "F16 fmt2 identity fetch = channel replicated grey");
          }
        }
        // ---- F17: movie fill shape (tiled, endian 2, swz 60A) ----
        // Build-566 census: 1483/BEA bind 44CE2710/43505540/43505500,
        // fmt6 1280x672 tiled endian2 swz60A exp 0/-1/-2, one data page.
        // TW2_UsmFillSurface writes texel bytes [FF,B,G,R] at the Xenos
        // tiled offset plus a 48x48 white block; census guest lanes were
        // 0.7,255,0.7,255 (raw FF00FF00 + white block), not fill colour.
        // F14's guest texture was linear/endian0, so this exact
        // fill->upload->sample chain was never fixture-tested. Fill a
        // known colour exactly as the movie fill does and assert the
        // fetch returns it (R/B order printed, either order accepted);
        // then the census pattern itself; then a resolve overwriting
        // the alias (1483-after-resolve shape, no movie re-upload in
        // the harness: TW2_UsmPictureSeq is absent).
        {
          auto tiled_off = [](uint32_t x, uint32_t y, uint32_t pitch) {
            auto align_mask = [](uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); };
            const uint32_t tiles_per_row = align_mask(pitch, 32) >> 5;
            const uint32_t shift = 2 + 6;
            const uint32_t tile = (((x >> 5) + (y >> 5) * tiles_per_row) << shift) & 0x1FFFFFFFu;
            const uint32_t micro = (((x & 7) + ((y << 2) & 0x18)) << shift) >> 6;
            const uint32_t a = 2 * (tile + (micro & ~0xFu)) + (micro & 0xF) +
                               (((y >> 3) & 1) << shift) + ((y & 1) << 4);
            const uint32_t b = ((2 * ((x >> 3) + ((y >> 2) & 2))) & 6) + ((y >> 4) & 1);
            return ((b & 1) << 11) + (((a >> 6) & 7) << 8) + ((b & ~1u) << 5) +
                   ((a & ~0x1FFu) << 3) + (a & 0x3F);
          };
          auto make_movie_tex = [&](uint32_t va, uint32_t data_va, int exp_adjust) {
            uint32_t fetch[6];
            fetch[0] = 2 | (2u << 10) | (2u << 13) | (2u << 16) | (40u << 22) | (1u << 31);
            fetch[1] = 6 | (2u << 6) | (data_va & ~0xFFFu);  // fmt6, endian 2
            fetch[2] = 1279u | (671u << 13);                 // 1280x672
            fetch[3] = (0x60Au << 1) | (uint32_t(exp_adjust & 0x3F) << 13) | (1u << 19) |
                       (1u << 21) | (2u << 23);
            fetch[4] = 0;
            fetch[5] = (1u << 9);
            put32(va + 0x00, 0x100000 | 3);
            put32(va + 0x04, 1);
            for (uint32_t i = 0; i < 6; ++i)
              put32(va + 0x1C + i * 4, fetch[i]);
            return va;
          };
          constexpr uint32_t kMovieData = 0x0D000000, kPatternData = 0x0E000000;
          constexpr uint32_t kMovieVa0 = 0x08020000, kMovieVa1 = 0x08021000,
                             kMovieVa2 = 0x08022000, kPatternVa = 0x08023000;
          make_movie_tex(kMovieVa0, kMovieData, 0);
          make_movie_tex(kMovieVa1, kMovieData, -1);
          make_movie_tex(kMovieVa2, kMovieData, -2);
          make_movie_tex(kPatternVa, kPatternData, 0);
          // Known colour R200 G100 B50, fill byte order [FF,B,G,R].
          for (uint32_t y = 0; y < 672; ++y)
            for (uint32_t x = 0; x < 1280; ++x) {
              uint8_t *t = guest + kMovieData + tiled_off(x, y, 1280);
              t[0] = 0xFF; t[1] = 50; t[2] = 100; t[3] = 200;
            }
          for (uint32_t y = 0; y < 48; ++y)
            for (uint32_t x = 0; x < 48; ++x) {
              uint8_t *t = guest + kMovieData + tiled_off(x, y, 1280);
              t[0] = t[1] = t[2] = t[3] = 0xFF;
            }
          auto colour_ok = [](const Mean &m, double scale) {
            const bool rb = (Near(m.r, 200 * scale) && Near(m.b, 50 * scale)) ||
                            (Near(m.r, 50 * scale) && Near(m.b, 200 * scale));
            return rb && Near(m.g, 100 * scale);
          };
          {
            Mean m = sample_tex(kMovieVa0, "F17 movie fill exp0");
            check3(colour_ok(m, 1.0),
                   "F17 movie fill colour reaches fetch exp0 (tiled/endian2/60A)");
          }
          {
            Mean m = sample_tex(kMovieVa1, "F17 movie fill exp-1");
            check3(colour_ok(m, 0.5), "F17 movie fill colour x2^-1 at exp-1 bind");
          }
          {
            Mean m = sample_tex(kMovieVa2, "F17 movie fill exp-2");
            check3(colour_ok(m, 0.25), "F17 movie fill colour x2^-2 at exp-2 bind");
          }
          // Census guest pattern raw FF00FF00 over the whole extent:
          // model says it samples green (0,255,0); black here would
          // convict the upload/view of the exact census content.
          for (uint32_t i = 0; i < 1280u * 672u * 4u; i += 4) {
            guest[kPatternData + i + 0] = 0xFF;
            guest[kPatternData + i + 1] = 0x00;
            guest[kPatternData + i + 2] = 0xFF;
            guest[kPatternData + i + 3] = 0x00;
          }
          {
            Mean m = sample_tex(kPatternVa, "F17 census pattern FF00FF00");
            check3(m.r < 40 && Near(m.g, 255) && m.b < 40,
                   "F17 census pattern samples green, not black (model)");
          }
          // Resolve black into the movie alias, then sample exp-2:
          // the resolve overwrites the uploaded picture in the shared
          // host texture (device re-upload gate is the only rescue).
          draw_const(kSurfaceVa, 0.0f, 0.0f, 0.0f, "F17 black into final");
          cur_surface_va = kSurfaceVa;
          resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kMovieVa0);
          {
            Mean m = sample_tex(kMovieVa2, "F17 movie alias after black resolve");
            check3(m.r < 40 && m.g < 40 && m.b < 40,
                   "F17 resolve into alias overwrites movie host content");
          }
        }
        // Header VAs clear of kVbVa (0x08030000) and the make_vb pages
        // (0x08031000-0x0803F000): at 0x0802A000 the solid_tex headers
        // marched into the vertex buffer (tex_exp_grey header at
        // 0x08030000), corrupting the quad to half coverage - every
        // F19/F20 mean was half red clear + half drawn colour.
        uint32_t f19_va = 0x08050000, f19_data = 0x0F000000;
        // ---- F19: full census chain replay, synthetic BEA/C14B PS ----
        // Census composite frame: BEA (s0=movie 2710 exp0, s1=stale 21E0,
        // s3=depth) -> 1E40 HDR bias+4 -> resolve F0000000 -> 1DF0 fmt26
        // -> C14B (s0=1DF0, s1=28C0 1x1 exposure) -> 2760 -> resolve ->
        // 2710 -> 1483 tfetch exp0/-1/-2 -> 2760. BEA/C14B bodies are
        // unknown (dump flaw, fixed F18 but needs a device log), so this
        // enumerates the plausible two-fetch forms (multiply / add /
        // mad-lerp / select) with census constants (BEA c0-c8, C14B
        // c50/c52-c57/c66, exposure c2 shown-but-unread) and known
        // inputs: movie colour (200,100,50), stale 21E0 black/white/
        // grey, exposure texel black/white/grey. Which forms zero RGB
        // (alpha 1: the device signature) with census constants, and
        // which guest input must be nonzero for colour out, bounds
        // what any future device log must measure. Two-fetch PS
        // containers extend kPsTex: CF exec count 3, sequence bits
        // fetch,fetch,alu; fetch s1->r2 is constIndex 1, dst 2;
        // ALU dword2 src selects + opcode (mul 1, add 0, max=mov 2,
        // mad 11 with c53 as third source).
        {
          auto make_ps2 = [&](uint32_t va, uint32_t alu_dword2) {
            const uint32_t words[] = {
                0x102A1100, 0x00000048, 0x00000030, 0, 0, 0, 0x00000024, 0, 0,
                0, 0x00000030, 0, 0, 0, 0x00000020, 0, 0x00000001, 0x00000050,
                0x00053001, 0x00002000, 0x00000000,  // CF fetch,fetch,alu
                0x90001001, 0x0FFFF688, 0x00004000,  // tfetch s0 -> r1
                0x90102001, 0x0FFFF688, 0x00004000,  // tfetch s1 -> r2
                0xC80F8000, 0x00000000, alu_dword2};
            std::lock_guard lock(s.mutex);
            return CreateShaderRecordForHost(container(words, 30, va), true);
          };
          const uint32_t ps_mul = make_ps2(0x08025000, 0xE1010200u);   // oC0=r1*r2
          const uint32_t ps_add = make_ps2(0x08026000, 0xE0010200u);   // oC0=r1+r2
          const uint32_t ps_sel0 = make_ps2(0x08027000, 0xE2010100u);  // oC0=r1
          const uint32_t ps_sel1 = make_ps2(0x08028000, 0xE2020200u);  // oC0=r2
          const uint32_t ps_mad = make_ps2(0x08029000, 0xCB010235u);   // oC0=r1*r2+c53
          std::printf("TIER3 F19 ps mul=%08X add=%08X sel0=%08X sel1=%08X mad=%08X\n",
                      ps_mul, ps_add, ps_sel0, ps_sel1, ps_mad);
          check3(ps_mul && ps_add && ps_sel0 && ps_sel1 && ps_mad,
                 "F19 two-fetch PS records created (translated)");

          // Solid-colour linear fmt6 textures (guest bytes sampled
          // r,g,b,a in order, F12/F14) + 1x1 fmt24 exposure shape.
          auto solid_tex = [&](uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            const uint32_t va = f19_va, data = f19_data;
            f19_va += 0x1000;
            f19_data += 0x10000;
            uint32_t fetch[6];
            make_alias_tex(va, data, 6, 0, 0x688, 64, 0, 0, 0, fetch);
            put32(va + 0x1C + 8, 63u | (63u << 13));  // 64x64 solid
            for (uint32_t i = 0; i < 64u * 256u; ++i) {  // fill whole upload page (run43 half-scale was VB header overlap, above)
              guest[data + i * 4 + 0] = r;
              guest[data + i * 4 + 1] = g;
              guest[data + i * 4 + 2] = b;
              guest[data + i * 4 + 3] = a;
            }
            return va;
          };
          const uint32_t tex_movie = solid_tex(200, 100, 50, 255);
          const uint32_t tex_stale_black = solid_tex(0, 0, 0, 255);    // 21E0 census
          const uint32_t tex_stale_white = solid_tex(255, 255, 255, 255);
          const uint32_t tex_stale_grey = solid_tex(128, 128, 128, 255);
          const uint32_t tex_exp_black = solid_tex(0, 0, 0, 255);      // 28C0 guest zero
          const uint32_t tex_exp_white = solid_tex(255, 255, 255, 255);
          const uint32_t tex_exp_grey = solid_tex(128, 128, 128, 255);
          // 28C0 exact shape: 1x1 fmt24 A00, resolve-fed grey (F16).
          const uint32_t tex_exp_1x1 = f19_va;
          {
            uint32_t fetch[6];
            make_alias_tex(tex_exp_1x1, f19_data, 24, 0, 0xA00, 32, 0, 0, 0, fetch);
            put32(tex_exp_1x1 + 0x1C + 8, 0);  // 1x1
            f19_va += 0x1000;
            f19_data += 0x10000;
            draw_const(kSurfaceVa, 0.5f, 0.5f, 0.5f, "F19 exposure grey into final");
            cur_surface_va = kSurfaceVa;
            resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, tex_exp_1x1);
          }

          // Snapshot with s0/s1 binds + census constants for both PS.
          auto snap2 = [&](uint32_t ps_va, uint32_t tex0, uint32_t tex1) {
            cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa;
            cur_stride = 32; cur_mask = 0xF; cur_tex_va = tex0;
            uint8_t *snap = make_snapshot(ps_va, 0x00010001, true);
            auto S32 = [&](uint32_t off, uint32_t v) {
              snap[off] = uint8_t(v >> 24); snap[off + 1] = uint8_t(v >> 16);
              snap[off + 2] = uint8_t(v >> 8); snap[off + 3] = uint8_t(v);
            };
            for (uint32_t i = 0; i < 6; ++i) {  // TextureFetch[1] at +24
              const uint8_t *p = guest + tex1 + 0x1C + i * 4;
              S32(0x480 + 24 + i * 4,
                  (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                      (uint32_t(p[2]) << 8) | p[3]);
            }
            S32(0x3278 + 4, tex1);  // bound texture slot 1
            // BEA shown constants + C14B shown constants (census).
            set_ps(snap, 2, 66.2910f, 66.2910f, 0, 0);       // exposure c2
            set_ps(snap, 3, 0, 0, 0, 1);
            set_ps(snap, 4, 1, 1, 1, 1);
            set_ps(snap, 5, 0, 0, 1, 1);
            set_ps(snap, 6, 2, 2, 2, 1);
            set_ps(snap, 8, 1280, 672, 0.0008f, 0.0015f);
            set_ps(snap, 50, 0.2126f, 0.7152f, 0.0722f, 0);  // luminance
            set_ps(snap, 52, 1, 1, 1, 1);
            set_ps(snap, 53, 0.4545f, 0.4545f, 0.4545f, 1);
            set_ps(snap, 54, 0, 0, 0, 1);
            set_ps(snap, 55, 1, 1, 1, 1);
            set_ps(snap, 56, 0, 1, 0.2207f, 1);
            set_ps(snap, 57, 0, 2, 0.5f, 2);
            set_ps(snap, 66, 1, 1, 1, 1);
            return snap;
          };
          // One census frame: BEA into HDR, resolve to 1DF0, C14B into
          // final, read final. Returns final mean.
          auto chain = [&](uint32_t bea_ps, uint32_t bea_s1, uint32_t c14b_ps,
                           uint32_t c14b_s1, const char *label) {
            cur_surface_va = kHdrSurfaceVa;
            draw_only(snap2(bea_ps, tex_movie, bea_s1), label);
            cur_surface_va = kHdrSurfaceVa;
            resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0xF0000000u,
                         kFmt26TexVa);
            cur_surface_va = kSurfaceVa;
            Mean m = draw_and_read(snap2(c14b_ps, kFmt26TexVa, c14b_s1), label);
            std::printf("TIER3 F19 %s final=%.1f,%.1f,%.1f max_rgb=%u\n", label, m.r,
                        m.g, m.b, m.max_rgb);
            return m;
          };
          auto is_colour = [](const Mean &m) {
            return Near(m.r, 200) && Near(m.g, 100) && Near(m.b, 50);
          };
          auto is_black = [](const Mean &m) {
            return m.r < 12 && m.g < 12 && m.b < 12;
          };
          {
            Mean m = sample_tex(tex_movie, "F19 diag movie solid sample");
            check3(Near(m.r, 200) && Near(m.g, 100) && Near(m.b, 50),
                   "F19 diag movie solid texture samples known colour");
            Mean w = sample_tex(tex_stale_white, "F19 diag stale white sample");
            check3(Near(w.r, 255) && Near(w.g, 255) && Near(w.b, 255),
                   "F19 diag stale white texture samples white");
          }
          // Multiply forms: either stale-black or exposure-black
          // zeroes RGB (device signature); both white holds colour.
          check3(is_black(chain(ps_mul, tex_stale_black, ps_mul, tex_exp_white,
                                "F19 mul stale-black exp-white")),
                 "F19 BEA mul x stale-black 21E0 zeroes chain");
          check3(is_colour(chain(ps_mul, tex_stale_white, ps_mul, tex_exp_white,
                                 "F19 mul stale-white exp-white")),
                 "F19 mul with stale+exposure white holds movie colour");
          check3(is_black(chain(ps_mul, tex_stale_white, ps_mul, tex_exp_black,
                                "F19 mul stale-white exp-black")),
                 "F19 C14B mul x exposure-black 28C0 zeroes chain");
          {
            Mean m = chain(ps_mul, tex_stale_grey, ps_mul, tex_exp_white,
                           "F19 mul stale-grey exp-white");
            check3(Near(m.r, 100) && Near(m.g, 50) && Near(m.b, 25),
                   "F19 mul x stale-grey halves colour (not zero)");
          }
          {
            Mean m = chain(ps_mul, tex_stale_white, ps_mul, tex_exp_1x1,
                           "F19 mul stale-white exp-1x1-grey");
            check3(Near(m.r, 100) && Near(m.g, 50) && Near(m.b, 25),
                   "F19 C14B mul x 1x1 fmt24 exposure grey halves colour");
          }
          // Add forms: black inputs cannot zero the chain.
          check3(is_colour(chain(ps_add, tex_stale_black, ps_add, tex_exp_black,
                                 "F19 add stale-black exp-black")),
                 "F19 add forms: black stale+exposure cannot zero colour");
          // Select forms: only selecting the black input zeroes.
          check3(is_colour(chain(ps_sel0, tex_stale_black, ps_sel0, tex_exp_black,
                                 "F19 select-movie select-1DF0")),
                 "F19 select forms ignoring black inputs hold colour");
          check3(is_black(chain(ps_sel1, tex_stale_black, ps_sel0, tex_exp_white,
                                "F19 select-stale-black")),
                 "F19 BEA select stale-black zeroes chain");
          check3(is_black(chain(ps_sel0, tex_stale_black, ps_sel1, tex_exp_black,
                                "F19 select-exposure-black")),
                 "F19 C14B select exposure-black zeroes chain");
          // Mad/lerp form: tex*exp-black + c53 grey = flat grey,
          // colour lost but not black (distinct from device RGB 0).
          {
            Mean m = chain(ps_sel0, tex_stale_black, ps_mad, tex_exp_black,
                           "F19 mad exp-black +c53");
            check3(Near(m.r, 116) && Near(m.g, 116) && Near(m.b, 116),
                   "F19 C14B mad x exp-black + c53 = flat grey, not black");
          }
          {
            Mean m = chain(ps_sel0, tex_stale_black, ps_mad, tex_exp_white,
                           "F19 mad exp-white +c53");
            check3(m.r > 240 && Near(m.g, 216) && Near(m.b, 166),
                   "F19 C14B mad x exp-white + c53 brightens, colour kept");
          }
          // Repeat frames: mul/white chain x3, colour stable (no
          // per-frame decay through HDR/resolve/final).
          for (int iter = 1; iter <= 3; ++iter) {
            char label[64];
            std::snprintf(label, sizeof(label), "F19 repeat frame %d mul white", iter);
            Mean m = chain(ps_mul, tex_stale_white, ps_mul, tex_exp_white, label);
            char what[80];
            std::snprintf(what, sizeof(what), "F19 repeat frame %d colour stable", iter);
            check3(is_colour(m), what);
          }
          // 1483 leg: resolve final into alias, tfetch exp0/-1/-2.
          {
            cur_surface_va = kSurfaceVa;
            resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u,
                         kFeedbackTexVa);
            Mean m = sample_tex(kFeedbackTexVa, "F19 1483-leg sample exp0");
            check3(is_colour(m), "F19 resolve final->2710 then fetch = colour");
          }
        }
        // ---- F20: movie re-upload gate, real seq/fill seams ----
        // F17 proved resolve overwrites the alias and only the
        // movie_seq gate rescues it; the harness had no seq/fill
        // (weak symbols absent). Strong definitions at file scope
        // now drive the real gate: naming (exp bind, sampled guest
        // bytes zero, first-12-or-every-600th sampled bind), fill,
        // GuestPictureNonzero stride-64, alias upload, resolve
        // re-arm (MarkResolveWrittenLocked movie_seq=0), retry
        // budget on zero bytes. Order variations assert the sampled
        // colour; red here convicts gate timing in CI.
        {
          const uint32_t kGateVa = f19_va, kGateVa1 = f19_va + 0x1000,
                         kGateVa2 = f19_va + 0x2000;
          const uint32_t kGateData = 0x0E800000;  // clear of F17 pattern + record heap
          auto make_gate_tex = [&](uint32_t va, int exp_adjust) {
            uint32_t fetch[6];
            make_alias_tex(va, kGateData, 6, exp_adjust, 0x60A, 1280, 0, 0, 0, fetch);
            fetch[0] |= 1u << 31;        // tiled (census movie shape)
            fetch[1] |= 2u << 6;         // endian 2
            fetch[2] = 1279u | (671u << 13);  // 1280x672
            for (uint32_t i = 0; i < 6; ++i)
              put32(va + 0x1C + i * 4, fetch[i]);
            return fetch[0];
          };
          uint32_t gate_fetch_words[6];
          make_gate_tex(kGateVa, 0);
          make_gate_tex(kGateVa1, -1);
          make_gate_tex(kGateVa2, -2);
          for (uint32_t i = 0; i < 6; ++i) {
            const uint8_t *p = guest + kGateVa1 + 0x1C + i * 4;
            gate_fetch_words[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                                  (uint32_t(p[2]) << 8) | p[3];
          }
          // Naming: guest zero, seq 0, fill mode 0 (writes nothing).
          // Direct binds until the sampled-bind counter lands on a
          // naming slot (<=600 binds) or the movie is named.
          g_f20_seq = 0;
          g_f20_fill_mode = 0;
          uint32_t binds = 0;
          {
            std::lock_guard lock(s.mutex);
            TextureFetch fetch;
            for (uint32_t i = 0; i < 6; ++i) fetch.dword[i] = gate_fetch_words[i];
            while (tw2de::renut_gpu::EmptyMovieTexture() != kGateVa1 && binds < 700) {
              Video::EnsureCommandListLocked();
              BindTextureLocked(kGateVa1, fetch, nullptr);
              ++binds;
            }
          }
          std::printf("TIER3 F20 naming binds=%u empty_movie=%08X gate_va=%08X\n", binds,
                      tw2de::renut_gpu::EmptyMovieTexture(), kGateVa1);
          check3(tw2de::renut_gpu::EmptyMovieTexture() == kGateVa1,
                 "F20 movie named by exp bind over zero guest bytes");
          auto gate_colour = [](const Mean &m) {
            // Fill colour R200 G100 B50, R/B either order (F17).
            const bool rb = (Near(m.r, 200) && Near(m.b, 50)) ||
                            (Near(m.r, 50) && Near(m.b, 200));
            return rb && Near(m.g, 100);
          };
          auto resolve_into_gate = [&](float r, float g, float b, const char *label) {
            draw_const(kSurfaceVa, r, g, b, label);
            cur_surface_va = kSurfaceVa;
            resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kGateVa);
          };
          // Census order: resolve black into alias, then bind/draw.
          g_f20_seq = 1;
          g_f20_fill_mode = 1;
          resolve_into_gate(0, 0, 0, "F20 black into final (resolve->bind)");
          {
            Mean m = sample_tex(kGateVa, "F20 resolve-black then bind exp0");
            check3(gate_colour(m),
                   "F20 re-upload after resolve overwrites black (seq 1)");
          }
          // Held picture: same seq, resolve black again, bind. Only
          // the resolve re-arm (movie_seq=0) can rescue this.
          resolve_into_gate(0, 0, 0, "F20 black into final (held seq)");
          {
            Mean m = sample_tex(kGateVa, "F20 resolve-black held seq bind");
            check3(gate_colour(m),
                   "F20 held seq re-uploads after resolve (re-arm works)");
          }
          // Bind/upload first, resolve black after, then draw: the
          // draw's bind must re-upload (1483 order variation).
          {
            Mean m = sample_tex(kGateVa, "F20 bind before resolve");
            check3(gate_colour(m), "F20 bind before resolve samples colour");
          }
          resolve_into_gate(0, 0, 0, "F20 black into final (bind->resolve)");
          {
            Mean m = sample_tex(kGateVa2, "F20 bind->resolve->draw exp-2");
            const bool rb = (Near(m.r, 50) && Near(m.b, 12)) ||
                            (Near(m.r, 12) && Near(m.b, 50));
            check3(rb && Near(m.g, 25),
                   "F20 draw after resolve re-uploads, exp-2 scale");
          }
          // New picture seq: fill runs again, colour still lands.
          g_f20_seq = 2;
          resolve_into_gate(0, 0, 0, "F20 black into final (seq 2)");
          {
            Mean m = sample_tex(kGateVa, "F20 seq2 resolve-black then bind");
            check3(gate_colour(m), "F20 new seq re-upload after resolve");
          }
          // Census guest pattern: fill writes raw FF00FF00. Stride-64
          // GuestPictureNonzero hits the FF lane (alpha-only blind
          // spot passes), upload lands, sample is green not black.
          g_f20_seq = 3;
          g_f20_fill_mode = 2;
          resolve_into_gate(0, 0, 0, "F20 black into final (pattern)");
          {
            Mean m = sample_tex(kGateVa, "F20 pattern fill after resolve");
            check3(m.r < 40 && Near(m.g, 255) && m.b < 40,
                   "F20 FF00FF00 pattern re-upload samples green");
          }
          // Zero fill: seq advances, guest bytes zero. Resolve white
          // in first; binds must keep white (skip), never blacken,
          // across the retry budget; then a colour seq recovers.
          g_f20_seq = 4;
          g_f20_fill_mode = 3;
          resolve_into_gate(1, 1, 1, "F20 white into final (zero fill)");
          for (int i = 0; i < 3; ++i) {
            Mean m = sample_tex(kGateVa, "F20 zero-fill bind keeps resolve");
            check3(Near(m.r, 255) && Near(m.g, 255) && Near(m.b, 255),
                   "F20 zero guest bytes keep resolved picture");
          }
          g_f20_seq = 5;
          g_f20_fill_mode = 1;
          resolve_into_gate(0, 0, 0, "F20 black into final (recovery)");
          {
            Mean m = sample_tex(kGateVa, "F20 recovery colour seq");
            check3(gate_colour(m), "F20 colour seq recovers after zero fill");
          }
          std::printf("TIER3 F20 fill_calls=%u seq=%llu\n", g_f20_fill_calls,
                      (unsigned long long)g_f20_seq);
          g_f20_seq = 0;
          g_f20_fill_mode = 0;
        }
        // ---- F27: dedicated movie upload image ----
        // The movie picture must not upload into the resolve
        // destination's render-target image (the image a resolve
        // overwrites every frame, and the one that samples
        // (0,0,0,1) on the device while every recorded step looks
        // right). It uploads into a dedicated non-render-target,
        // single-level child of the owner (HostTexture::movie_upload)
        // and binds sample the child: exp variants share the child
        // slot, a held seq after a resolve writes no descriptor, a
        // zero guest picture switches back to the owner (resolved
        // white), and recovery switches to the child again. Colour
        // is pinned R/B (fill R200 G100 B50 samples 200,100,50, not
        // swapped: the child's view carries the owner's
        // view_swap_red_blue). Structural asserts are red before
        // the dedicated image exists; colour was already green
        // through the owner image in CI (F20), so colour alone
        // cannot convict the image choice - structure can.
        // sample_tex presents 4 frames per leg (>= two presents).
        {
          const uint32_t kGateVa = f19_va, kGateVa1 = f19_va + 0x1000,
                         kGateVa2 = f19_va + 0x2000;
          (void)kGateVa1;  // the named movie VA (F20); binds use exp0/exp-2
          auto pinned = [](const Mean &m) {
            return Near(m.r, 200) && Near(m.g, 100) && Near(m.b, 50);
          };
          auto resolve_into_gate = [&](float r, float g, float b, const char *label) {
            draw_const(kSurfaceVa, r, g, b, label);
            cur_surface_va = kSurfaceVa;
            resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kGateVa);
          };
          auto direct_bind = [&](uint32_t va) {
            std::lock_guard lock(s.mutex);
            TextureFetch fetch;
            for (uint32_t i = 0; i < 6; ++i) {
              const uint8_t *p = guest + va + 0x1C + i * 4;
              fetch.dword[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                               (uint32_t(p[2]) << 8) | p[3];
            }
            Video::EnsureCommandListLocked();
            BindEffects fx;
            return BindTextureLocked(va, fetch, &fx);
          };
          // Structural state of the owner/child behind a binding.
          struct F27Shape {
            bool owner = false, child = false, child_rt = true;
            uint32_t child_mip = 0, child_alloc_w = 0, child_alloc_h = 0;
            uint32_t owner_slot = UINT32_MAX, child_slot = UINT32_MAX;
            bool shadow_is_child = false, shadow_is_owner = false;
          };
          auto shape_of = [&](const TextureBinding &binding) {
            std::lock_guard lock(s.mutex);
            F27Shape shape;
            HostTexture *owner = FindHostTextureLocked(kGateVa);
            shape.owner = owner != nullptr;
            if (owner) {
              shape.owner_slot = owner->slot;
              if (owner->movie_upload) {
                const HostTexture &child = *owner->movie_upload;
                shape.child = true;
                shape.child_rt = child.render_target;
                shape.child_mip = child.mip_levels;
                shape.child_alloc_w = child.alloc_width;
                shape.child_alloc_h = child.alloc_height;
                shape.child_slot = child.slot;
                if (binding.slot < 8192u)
                  shape.shadow_is_child =
                      s.texture_shadow[binding.slot].texture == child.texture.get();
              }
              if (binding.slot < 8192u)
                shape.shadow_is_owner =
                    s.texture_shadow[binding.slot].texture == owner->texture.get();
            }
            return shape;
          };
          auto check_child_binding = [&](const TextureBinding &binding, const char *what) {
            const F27Shape shape = shape_of(binding);
            std::printf("TIER3 F27 %s slot=%u owner_slot=%u child_slot=%u child=%d "
                        "child_rt=%d mip=%u alloc=%ux%u shadow_child=%d gpu_written=%d "
                        "scale=%u lod=%u drs=%u stacked=%d\n",
                        what, binding.slot, shape.owner_slot, shape.child_slot,
                        shape.child ? 1 : 0, shape.child_rt ? 1 : 0, shape.child_mip,
                        shape.child_alloc_w, shape.child_alloc_h,
                        shape.shadow_is_child ? 1 : 0, binding.gpu_written ? 1 : 0,
                        binding.scale.code, binding.lod_scale.code, binding.drs_code,
                        binding.stacked ? 1 : 0);
            check3(shape.owner && shape.child && !shape.child_rt && shape.child_mip == 1 &&
                       shape.child_alloc_w == 1280 && shape.child_alloc_h == 672 &&
                       binding.slot == shape.child_slot && binding.slot != shape.owner_slot &&
                       shape.shadow_is_child && !binding.gpu_written &&
                       binding.scale.code == 0 && binding.lod_scale.code == 0 &&
                       binding.drs_code == 0 && !binding.stacked &&
                       binding.dimension == TextureDimension::Tex2D,
                   what);
            return shape;
          };
          // Leg 1: new seq after a black resolve binds the child.
          g_f20_seq = 10;
          g_f20_fill_mode = 1;
          resolve_into_gate(0, 0, 0, "F27 black into final (seq 10)");
          const TextureBinding bind10 = direct_bind(kGateVa);
          check_child_binding(bind10, "F27 seq10 bind samples dedicated child image");
          {
            Mean m = sample_tex(kGateVa, "F27 seq10 sample exp0");
            check3(pinned(m), "F27 seq10 colour exact pinned R/B 200,100,50");
            Mean m2 = sample_tex(kGateVa, "F27 seq10 sample exp0 again");
            check3(pinned(m2), "F27 seq10 colour held second leg present");
          }
          // Leg 2: exp-2 alias bind shares the child slot, x2^-2.
          {
            const TextureBinding bind_exp2 = direct_bind(kGateVa2);
            check3(bind_exp2.slot == bind10.slot && !bind_exp2.gpu_written,
                   "F27 exp-2 alias bind same child slot");
            Mean m = sample_tex(kGateVa2, "F27 exp-2 sample");
            check3(Near(m.r, 50) && Near(m.g, 25) && Near(m.b, 12),
                   "F27 exp-2 colour pinned R/B x2^-2");
          }
          // Leg 3: held seq, resolve black again: the re-armed gate
          // re-uploads into the child but writes no descriptor.
          resolve_into_gate(0, 0, 0, "F27 black into final (held seq 10)");
          uint64_t writes_before = 0, writes_after = 0;
          {
            std::lock_guard lock(s.mutex);
            writes_before = s.descriptor_slot_writes;
          }
          const TextureBinding bind_held = direct_bind(kGateVa);
          {
            std::lock_guard lock(s.mutex);
            writes_after = s.descriptor_slot_writes;
          }
          std::printf("TIER3 F27 held-seq descriptor writes delta=%llu\n",
                      (unsigned long long)(writes_after - writes_before));
          check3(writes_after == writes_before,
                 "F27 held-seq bind descriptor writes delta 0");
          check_child_binding(bind_held, "F27 held-seq bind still samples child");
          {
            Mean m = sample_tex(kGateVa, "F27 held seq sample");
            check3(pinned(m), "F27 held seq colour exact pinned R/B");
          }
          // Leg 4: census pattern picture into the child, green.
          g_f20_seq = 11;
          g_f20_fill_mode = 2;
          resolve_into_gate(0, 0, 0, "F27 black into final (pattern seq 11)");
          {
            Mean m = sample_tex(kGateVa, "F27 pattern sample");
            check3(m.r < 40 && Near(m.g, 255) && m.b < 40,
                   "F27 pattern FF00FF00 samples green from child");
            const TextureBinding bind_pattern = direct_bind(kGateVa);
            check_child_binding(bind_pattern, "F27 pattern bind samples child");
          }
          // Leg 5: zero guest picture switches back to the owner:
          // resolved white is kept, never blackened.
          g_f20_seq = 12;
          g_f20_fill_mode = 3;
          resolve_into_gate(1, 1, 1, "F27 white into final (zero seq 12)");
          {
            const TextureBinding bind_zero = direct_bind(kGateVa);
            const F27Shape shape = shape_of(bind_zero);
            std::printf("TIER3 F27 zero-fill slot=%u owner_slot=%u child_slot=%u "
                        "shadow_owner=%d gpu_written=%d\n",
                        bind_zero.slot, shape.owner_slot, shape.child_slot,
                        shape.shadow_is_owner ? 1 : 0, bind_zero.gpu_written ? 1 : 0);
            check3(bind_zero.slot == shape.owner_slot && shape.shadow_is_owner &&
                       bind_zero.gpu_written,
                   "F27 zero-fill bind switches back to owner image");
            Mean m = sample_tex(kGateVa, "F27 zero-fill sample keeps white");
            check3(Near(m.r, 255) && Near(m.g, 255) && Near(m.b, 255),
                   "F27 zero guest bytes keep resolved white");
            Mean m2 = sample_tex(kGateVa, "F27 zero-fill sample keeps white again");
            check3(Near(m2.r, 255) && Near(m2.g, 255) && Near(m2.b, 255),
                   "F27 zero guest bytes keep white second leg present");
          }
          // Leg 6: recovery colour seq switches to the child again.
          g_f20_seq = 13;
          g_f20_fill_mode = 1;
          resolve_into_gate(0, 0, 0, "F27 black into final (recovery seq 13)");
          {
            const TextureBinding bind_recovery = direct_bind(kGateVa);
            check_child_binding(bind_recovery, "F27 recovery bind samples child again");
            Mean m = sample_tex(kGateVa, "F27 recovery sample");
            check3(pinned(m), "F27 recovery colour exact pinned R/B");
            Mean m2 = sample_tex(kGateVa, "F27 recovery sample again");
            check3(pinned(m2), "F27 recovery colour held second leg present");
          }
          std::printf("TIER3 F27 fill_calls=%u seq=%llu\n", g_f20_fill_calls,
                      (unsigned long long)g_f20_seq);
          g_f20_seq = 0;
          g_f20_fill_mode = 0;
        }
        // ---- F21: descriptor written after bind, then rebound ----
        // No UPDATE_AFTER_BIND on the device shape (plain layouts,
        // validation on in CI): the heap set is bound once per
        // segment, FillTextures writes brand-new slots mid-segment.
        // Leg 1: draw A (binds the heap), then draw B sampling a
        // texture never bound before, same command list, no present
        // between: B's slot is written after the bind, so the
        // rebind-after-write fix must record an extra heap bind
        // before B and B must sample its known colour. Lavapipe
        // consumes descriptors at execution, so colour alone cannot
        // convict Turnip timing; the rebind counter is the proof
        // the recorded stream now re-emits descriptor state, and
        // validation must stay clean (workflow greps VUID).
        // Leg 2 (steady state, census slot-6 shape): same A then B
        // again in one list; both slots write-once, identical
        // rewrites early-out, so zero extra rebinds = zero cost
        // where the decisive binds live.
        {
          constexpr uint32_t kF21VaA = 0x08051000, kF21DataA = 0x11000000;
          constexpr uint32_t kF21VaB = 0x08052000, kF21DataB = 0x11800000;
          uint32_t f21_fetch[6];
          make_alias_tex(kF21VaA, kF21DataA, 6, 0, 0x688, 1280, 0, 0, 0, f21_fetch);
          make_alias_tex(kF21VaB, kF21DataB, 6, 0, 0x688, 1280, 0, 0, 0, f21_fetch);
          // Guest fmt6 bytes [B,G,R,A]; R/B may swap through the
          // chain (F17), G is the discriminator either way.
          for (uint32_t i = 0; i < 1280u * 720u; ++i) {
            guest[kF21DataA + i * 4 + 0] = 60;
            guest[kF21DataA + i * 4 + 1] = 180;
            guest[kF21DataA + i * 4 + 2] = 30;
            guest[kF21DataA + i * 4 + 3] = 255;
            guest[kF21DataB + i * 4 + 0] = 90;
            guest[kF21DataB + i * 4 + 1] = 40;
            guest[kF21DataB + i * 4 + 2] = 220;
            guest[kF21DataB + i * 4 + 3] = 255;
          }
          auto f21_counters = [&]() {
            std::lock_guard lock(s.mutex);
            return std::pair<uint64_t, uint64_t>(s.descriptor_rebinds,
                                                 s.descriptor_slot_writes);
          };
          auto f21_pair = [&](const char *label_a, const char *label_b) {
            cur_decl_va = decl_va; cur_vs_va = vs_va; cur_vb_va = kVbVa;
            cur_stride = 32; cur_surface_va = kSurfaceVa;
            cur_tex_va = kF21VaA;
            draw_only(make_snapshot(ps_tex_va, 0x00010001, true), label_a);
            cur_tex_va = kF21VaB;
            draw_only(make_snapshot(ps_tex_va, 0x00010001, true), label_b);
            return read_surface(kSurfaceVa, label_b);
          };
          auto f21_b_colour = [](const Mean &m) {
            const bool rb = (Near(m.r, 220) && Near(m.b, 90)) ||
                            (Near(m.r, 90) && Near(m.b, 220));
            return rb && Near(m.g, 40);
          };
          const auto before1 = f21_counters();
          Mean m1 = f21_pair("F21 leg1 draw A binds heap",
                             "F21 leg1 draw B new slot after bind");
          const auto after1 = f21_counters();
          std::printf("TIER3 F21 leg1 rebinds +%llu slot_writes +%llu mean=%.1f,%.1f,%.1f\n",
                      (unsigned long long)(after1.first - before1.first),
                      (unsigned long long)(after1.second - before1.second),
                      m1.r, m1.g, m1.b);
          check3(after1.second > before1.second,
                 "F21 leg1 new texture slot written after bind (emit)");
          check3(after1.first > before1.first,
                 "F21 leg1 rebind-after-write recorded before draw B");
          check3(f21_b_colour(m1),
                 "F21 leg1 descriptor written after bind then rebound samples colour");
          const auto before2 = f21_counters();
          Mean m2 = f21_pair("F21 leg2 draw A steady",
                             "F21 leg2 draw B steady");
          const auto after2 = f21_counters();
          std::printf("TIER3 F21 leg2 rebinds +%llu slot_writes +%llu mean=%.1f,%.1f,%.1f\n",
                      (unsigned long long)(after2.first - before2.first),
                      (unsigned long long)(after2.second - before2.second),
                      m2.r, m2.g, m2.b);
          check3(after2.first == before2.first,
                 "F21 leg2 steady-state slots cost zero extra rebinds");
          check3(f21_b_colour(m2),
                 "F21 leg2 steady-state descriptor still samples colour");
        }
        // ---- F24: single-draw shader-form + UI coverage conviction ----
        // Design: single-draw-shader-turnip-verdict.md section 4 legs 1-5.
        // Lavapipe cannot convict Turnip consumption; red here convicts
        // renut translation/layout offline, green exonerates form +
        // coverage transform and leaves host-texel content upstream of
        // 1483 and Turnip consumption. All legs go through the real
        // DrawStateLocked path with known colour in. Containers are
        // built from the same shapes as F1-F21 (CF exec blocks of <=6
        // instructions, address = 12-byte slot, Exec/ExecEnd opcodes in
        // the 48-bit CF packing; ALU/fetch encodings per shader_code.h).
        {
          uint32_t f24_va = 0x08060000, f24_data = 0x12000000;
          auto f24_next_va = [&]() {
            const uint32_t v = f24_va;
            f24_va += 0x1000;
            return v;
          };
          auto f24_next_data = [&]() {
            const uint32_t v = f24_data;
            f24_data += 0x800000;
            return v;
          };
          struct Src {
            uint32_t reg;
            bool is_reg;
            uint32_t swz = 0;
            bool neg = false;
          };
          auto alu = [&](uint32_t dst, bool export_data, uint32_t mask, uint32_t opcode, Src a,
                         Src b, Src c, bool pred = false, bool cond = true) {
            const uint32_t w0 = (50u << 26) | (mask << 16) | (export_data ? 0x8000u : 0u) | dst;
            const uint32_t w1 = c.swz | (b.swz << 8) | (a.swz << 16) | (c.neg ? 1u << 24 : 0u) |
                                (b.neg ? 1u << 25 : 0u) | (a.neg ? 1u << 26 : 0u) |
                                (cond ? 1u << 27 : 0u) | (pred ? 1u << 28 : 0u);
            const uint32_t w2 = (opcode << 24) | (a.reg << 16) | (b.reg << 8) | c.reg |
                                (a.is_reg ? 1u << 31 : 0u) | (b.is_reg ? 1u << 30 : 0u) |
                                (c.is_reg ? 1u << 29 : 0u);
            return std::array<uint32_t, 3>{w0, w1, w2};
          };
          auto mov = [&](uint32_t dst, bool export_data, uint32_t mask, Src a, bool pred = false,
                         bool cond = true) {
            return alu(dst, export_data, mask, 2, a, a, a, pred, cond);  // Max = mov
          };
          auto tfetch = [&](uint32_t dst, uint32_t slot, uint32_t src_reg = 0, int ox = 0,
                            int oy = 0, bool pred = false, bool cond = true) {
            const uint32_t w0 = 0x90001001u | ((dst - 1) << 12) | (slot << 20) | (src_reg << 5);
            const uint32_t w1 = 0x0FFFF688u | (pred ? 0x80000000u : 0u);
            const uint32_t w2 = 0x4000u | ((uint32_t(ox) & 31u) << 16) |
                                ((uint32_t(oy) & 31u) << 21) |
                                (pred && cond ? 0x80000000u : 0u);
            return std::array<uint32_t, 3>{w0, w1, w2};
          };
          // CF exec blocks (<=6 instrs each) + instruction words.
          auto cf_and_code = [&](const std::vector<std::array<uint32_t, 3>> &instrs,
                                 const std::vector<bool> &is_fetch) {
            const uint32_t blocks = (uint32_t(instrs.size()) + 5) / 6;
            std::vector<uint32_t> words;
            uint32_t address = (blocks + 1) / 2;  // CF slots precede the code
            for (uint32_t blk = 0; blk < blocks; ++blk) {
              const uint32_t n = std::min(6u, uint32_t(instrs.size()) - blk * 6);
              uint32_t seq = 0;
              for (uint32_t i = 0; i < n; ++i)
                if (is_fetch[blk * 6 + i])
                  seq |= 1u << (2 * i);
              const uint64_t cf = uint64_t(address) | (uint64_t(n) << 12) |
                                  (uint64_t(seq) << 16) |
                                  (uint64_t(blk + 1 == blocks ? 2 : 1) << 44);
              address += n;
              if (blk % 2 == 0) {
                words.push_back(uint32_t(cf));
                words.push_back(uint32_t(cf >> 32));
                words.push_back(0);
              } else {
                words[words.size() - 2] |= uint32_t(cf & 0xFFFFu) << 16;
                words[words.size() - 1] = uint32_t(cf >> 16);
              }
            }
            for (const auto &in : instrs)
              words.insert(words.end(), in.begin(), in.end());
            return words;
          };
          auto make_ps24 = [&](const std::vector<uint32_t> &interps,
                               const std::vector<std::array<uint32_t, 3>> &instrs,
                               const std::vector<bool> &is_fetch) {
            const std::vector<uint32_t> code = cf_and_code(instrs, is_fetch);
            std::vector<uint32_t> w(17 + interps.size() + code.size(), 0);
            w[0] = 0x102A1100;
            w[1] = uint32_t(17 + interps.size()) * 4;
            w[2] = uint32_t(code.size()) * 4;
            w[6] = 0x24;                    // shader offset
            w[10] = uint32_t(code.size()) * 4;
            w[14] = uint32_t(interps.size()) << 5;
            w[16] = 1;                      // outputs: oC0
            for (size_t i = 0; i < interps.size(); ++i)
              w[17 + i] = interps[i];
            for (size_t i = 0; i < code.size(); ++i)
              w[17 + interps.size() + i] = code[i];
            const uint32_t va = f24_next_va();
            std::lock_guard lock(s.mutex);
            return CreateShaderRecordForHost(container(w.data(), uint32_t(w.size()), va), true);
          };
          auto make_vs24 = [&](const std::vector<uint32_t> &elements,
                               const std::vector<uint32_t> &interps,
                               const std::vector<std::array<uint32_t, 3>> &instrs,
                               const std::vector<bool> &is_fetch) {
            const std::vector<uint32_t> code = cf_and_code(instrs, is_fetch);
            std::vector<uint32_t> w(18 + elements.size() + interps.size() + code.size(), 0);
            w[0] = 0x102A1101;
            w[1] = uint32_t(18 + elements.size() + interps.size()) * 4;
            w[2] = uint32_t(code.size()) * 4;
            w[6] = 0x24;
            w[10] = uint32_t(code.size()) * 4;
            w[14] = uint32_t(interps.size()) << 5;
            w[16] = uint32_t(elements.size());
            size_t at = 18;
            for (uint32_t e : elements)
              w[at++] = e;
            for (uint32_t e : interps)
              w[at++] = e;
            for (uint32_t c : code)
              w[at++] = c;
            const uint32_t va = f24_next_va();
            std::lock_guard lock(s.mutex);
            return CreateShaderRecordForHost(container(w.data(), uint32_t(w.size()), va), false);
          };
          const std::array<uint32_t, 3> kVfetchPos = {0x05F81000, 0x00260688, 0x00000008};
          const std::array<uint32_t, 3> kVfetchUv = {0x05F82000, 0x00260688, 0x00000408};
          const std::array<uint32_t, 3> kVfetchColor = {0x05F83000, 0x00060688, 0x00000203};
          const std::array<uint32_t, 3> kVfetchColor1 = {0x05F84000, 0x00060688, 0x00000203};
          // Interpolator words: usageIndex | usage<<4 | reg<<8.
          constexpr uint32_t kInterpTex0 = 0x50;    // TexCoord0, reg 0
          constexpr uint32_t kInterpColor0 = 0x2A0; // Color0, PS reg 2
          constexpr uint32_t kInterpColor1 = 0x2A1; // Color1, PS reg 2

          auto snap32 = [&](uint8_t *snap, uint32_t off, uint32_t v) {
            snap[off] = uint8_t(v >> 24);
            snap[off + 1] = uint8_t(v >> 16);
            snap[off + 2] = uint8_t(v >> 8);
            snap[off + 3] = uint8_t(v);
          };
          auto set_vs = [&](uint8_t *snap, uint32_t reg, float r, float g, float b, float a) {
            const float v[4] = {r, g, b, a};
            for (uint32_t i = 0; i < 4; ++i) {
              uint32_t bits;
              std::memcpy(&bits, &v[i], 4);
              snap32(snap, 0x480 + 0x300 + reg * 16 + i * 4, bits);
            }
          };
          struct F24Result {
            Mean mean;
            double lit = 0;
          };
          // One real draw + readback. tex0=0 means bind-less; extra_tex
          // binds slots 1..; depth/vte/mode <0 leave the snapshot value.
          auto f24_draw = [&](uint32_t ps_va, uint32_t decl, uint32_t vs, uint32_t vb,
                              uint32_t stride, uint32_t tex0,
                              const std::vector<uint32_t> &extra_tex, const char *label,
                              int64_t depth, int64_t vte, int64_t mode,
                              const std::function<void(uint8_t *)> &patch) {
            cur_decl_va = decl;
            cur_vs_va = vs;
            cur_vb_va = vb;
            cur_stride = stride;
            cur_mask = 0xF;
            cur_surface_va = kSurfaceVa;
            cur_tex_va = tex0;
            uint8_t *snap = make_snapshot(ps_va, 0x00010001, tex0 != 0);
            for (size_t i = 0; i < extra_tex.size(); ++i) {
              for (uint32_t j = 0; j < 6; ++j) {
                const uint8_t *p = guest + extra_tex[i] + 0x1C + j * 4;
                snap32(snap, 0x480 + uint32_t(i + 1) * 24 + j * 4,
                       (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                           (uint32_t(p[2]) << 8) | p[3]);
              }
              snap32(snap, 0x3278 + uint32_t(i + 1) * 4, extra_tex[i]);
            }
            if (depth >= 0)
              snap32(snap, 0x2934 + 0x00, uint32_t(depth));  // DepthControl
            if (mode >= 0)
              snap32(snap, 0x2934 + 0x14, uint32_t(mode));   // ModeControl
            if (vte >= 0)
              snap32(snap, 0x2934 + 0x18, uint32_t(vte));    // VteControl
            if (patch)
              patch(snap);
            F24Result out;
            out.mean = draw_and_read(snap, label);
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            if (LastHeadlessFrame(rgba, w, h) && w && h) {
              uint64_t lit = 0;
              for (size_t i = 0; i < size_t(w) * h; ++i) {
                const uint8_t *p = &rgba[i * 4];
                if ((p[0] > 60 || p[1] > 60 || p[2] > 60) && !(p[0] > 200 && p[1] < 20 && p[2] < 20))
                  ++lit;
              }
              out.lit = double(lit) / double(size_t(w) * h);
            }
            std::printf("TIER3 %s mean=%.1f,%.1f,%.1f lit=%.3f max_rgb=%u\n", label, out.mean.r,
                        out.mean.g, out.mean.b, out.lit, out.mean.max_rgb);
            return out;
          };
          auto near10 = [](double v, double want) { return v > want - 10 && v < want + 10; };
          // Solid/pattern fmt6 texture (1280x720, swz 60A, chosen exp).
          auto make_f24_tex = [&](uint32_t data_va, int exp_adjust) {
            const uint32_t va = f24_next_va();
            uint32_t fetch[6];
            make_alias_tex(va, data_va, 6, exp_adjust, 0x60A, 1280, 0, 0, 0, fetch);
            return va;
          };

          // ---- Leg 1: 1483-form FXAA ----
          // Centre tfetch + green diagonal taps + setp on luma range +
          // predicated dependent s1 exp-1 / s2 exp-2 taps at c65/c67
          // offsets + renormalised combine, oC0 = r9. Weights: centre
          // 0.25, s1 raw x0.5 weight 0.5, s2 raw x0.25 weight 0.5,
          // diagonals 0.125 each: flat total 0.875 of the texel.
          const uint32_t ps_fxaa = make_ps24(
              {kInterpTex0},
              {tfetch(1, 0), tfetch(2, 0, 0, 1, 1), tfetch(3, 0, 0, -1, -1),
               alu(4, false, 0x3, 0, {0, true}, {65, false}, {65, false}),   // r4 = r0 + c65
               alu(5, false, 0x3, 0, {0, true}, {67, false}, {67, false}),   // r5 = r0 + c67
               alu(6, false, 0xF, 0, {1, true}, {68, false, 0, true}, {68, false}),  // r6 = r1 - c68
               alu(15, false, 0x1, 22, {66, false}, {6, true, 1}, {66, false}),  // setpGtPush
               tfetch(7, 1, 4, 0, 0, true, true),   // predicated s1 exp-1
               tfetch(8, 2, 5, 0, 0, true, true),   // predicated s2 exp-2
               alu(9, false, 0xF, 11, {1, true}, {72, false}, {7, true}),   // mad r9=r1*c72+r7
               alu(9, false, 0xF, 11, {8, true}, {73, false}, {9, true}),   // mad r9=r8*c73+r9
               alu(9, false, 0xF, 11, {2, true}, {74, false}, {9, true}),   // diag taps
               alu(9, false, 0xF, 11, {3, true}, {74, false}, {9, true}),
               mov(0, true, 0xF, {9, true})},                                 // oC0 = r9
              {true, true, true, false, false, false, false, true, true, false, false, false,
               false, false});
          check3(ps_fxaa != 0, "F24 leg1 FXAA-form PS record created (translated)");
          auto fxaa_patch = [&](uint8_t *snap) {
            set_ps(snap, 65, -0.0004f, -0.0007f, 0.0004f, 0.0007f);   // census c65
            set_ps(snap, 66, 0, 0, 0, 0);
            set_ps(snap, 67, 0.0063f, 0.0119f, -0.0031f, -0.0060f);   // census c67
            set_ps(snap, 68, 0, 0.1f, 0, 0);                          // luma threshold
            set_ps(snap, 72, 0.25f, 0.25f, 0.25f, 0.25f);
            set_ps(snap, 73, 0.5f, 0.5f, 0.5f, 0.5f);
            set_ps(snap, 74, 0.125f, 0.125f, 0.125f, 0.125f);
          };
          {
            const uint32_t data = f24_next_data();
            for (uint32_t i = 0; i < 1280u * 720u; ++i) {
              guest[data + i * 4 + 0] = 160;
              guest[data + i * 4 + 1] = 80;
              guest[data + i * 4 + 2] = 40;
              guest[data + i * 4 + 3] = 255;
            }
            const uint32_t s0 = make_f24_tex(data, 0), s1 = make_f24_tex(data, -1),
                           s2 = make_f24_tex(data, -2);
            F24Result m = f24_draw(ps_fxaa, decl_va, vs_va, kVbVa, 32, s0, {s1, s2},
                                   "F24 leg1 FXAA flat", -1, -1, -1, fxaa_patch);
            const double hi = std::max(m.mean.r, m.mean.b), lo = std::min(m.mean.r, m.mean.b);
            check3(hi > 80 && m.mean.g > 0.4 * hi && m.mean.g < 0.6 * hi && lo > 0.15 * hi &&
                       lo < 0.4 * hi && m.lit > 0.95,
                   "F24 leg1 FXAA flat colour ratios held (centre+taps, exp binds)");
            // Diag: exp-1 / exp-2 alias binds sampled alone (F14 shape)
            // to localise the combine weight (run48 total was 0.625x).
            F24Result d1 = f24_draw(ps_tex_va, decl_va, vs_va, kVbVa, 32, s1, {},
                                    "F24 leg1 diag sample s1 exp-1 alone", -1, -1, -1, nullptr);
            check3(near10(std::max(d1.mean.r, d1.mean.b), 80) && near10(d1.mean.g, 40),
                   "F24 leg1 diag s1 exp-1 alone = half texel");
            F24Result d2 = f24_draw(ps_tex_va, decl_va, vs_va, kVbVa, 32, s2, {},
                                    "F24 leg1 diag sample s2 exp-2 alone", -1, -1, -1, nullptr);
            check3(near10(std::max(d2.mean.r, d2.mean.b), 40) && near10(d2.mean.g, 20),
                   "F24 leg1 diag s2 exp-2 alone = quarter texel");
            // Leg 5 (two-copy half): repeat across descriptor-copy
            // cycles; single-set is chosen at device creation and cannot
            // switch in-process (device A/B already covers it).
            check3(s.descriptor_copies == 2, "F24 leg5 harness runs two-copy+journal config");
            for (int rep = 1; rep <= 3; ++rep) {
              char label[64];
              std::snprintf(label, sizeof(label), "F24 leg5 FXAA repeat %d (copy cycle)", rep);
              F24Result r = f24_draw(ps_fxaa, decl_va, vs_va, kVbVa, 32, s0, {s1, s2}, label, -1,
                                     -1, -1, fxaa_patch);
              char what[80];
              std::snprintf(what, sizeof(what), "F24 leg5 repeat %d identical colour", rep);
              check3(near10(r.mean.r, m.mean.r) && near10(r.mean.g, m.mean.g) &&
                         near10(r.mean.b, m.mean.b),
                     what);
            }
          }
          {
            // Edge + range=0: left green 100 (predicate true), right
            // green 0 (predicate false, dependent taps skipped).
            const uint32_t data = f24_next_data();
            for (uint32_t y = 0; y < 720; ++y)
              for (uint32_t x = 0; x < 1280; ++x) {
                uint8_t *p = guest + data + (size_t(y) * 1280 + x) * 4;
                p[0] = 200;
                p[1] = x < 640 ? 100 : 0;
                p[2] = 50;
                p[3] = 255;
              }
            const uint32_t s0 = make_f24_tex(data, 0), s1 = make_f24_tex(data, -1),
                           s2 = make_f24_tex(data, -2);
            F24Result m = f24_draw(ps_fxaa, decl_va, vs_va, kVbVa, 32, s0, {s1, s2},
                                   "F24 leg1 FXAA edge/range0", -1, -1, -1, fxaa_patch);
            const double hi = std::max(m.mean.r, m.mean.b), lo = std::min(m.mean.r, m.mean.b);
            check3(hi > 85 && lo > 15 && lo < 55 && m.mean.g > 24 && m.mean.g < 45 &&
                       m.lit > 0.95,
                   "F24 leg1 FXAA edge lit, false predicate no NaN/black");
          }

          // ---- Leg 2a: fmt2 swz124 .w-mad with c2/c3 lerp (391A/B28B) ----
          const uint32_t kF24Fmt2Data = f24_next_data();
          for (uint32_t i = 0; i < 1280u * 720u; ++i)
            guest[kF24Fmt2Data + i] = 200;
          const uint32_t kF24Fmt2Va = f24_next_va();
          {
            uint32_t fetch[6];
            make_alias_tex(kF24Fmt2Va, kF24Fmt2Data, 2, 0, 0x124, 1280, 0, 0, 0, fetch);
          }
          const uint32_t ps_fmt2_mad = make_ps24(
              {kInterpTex0},
              {tfetch(1, 0),
               alu(0, true, 0xF, 11, {1, true, 0x1B}, {2, false}, {3, false})},  // oC0=r1.wwww*c2+c3
              {true, false});
          check3(ps_fmt2_mad != 0, "F24 leg2a fmt2 .w-mad PS record created");
          auto fmt2_patch = [&](uint8_t *snap) {
            set_ps(snap, 2, 1.0f, 0.5f, 0.25f, 1.0f);
            set_ps(snap, 3, 0.1f, 0.1f, 0.1f, 0.0f);
          };
          {
            F24Result m = f24_draw(ps_fmt2_mad, decl_va, vs_va, kVbVa, 32, kF24Fmt2Va, {},
                                   "F24 leg2a fmt2 .w-mad c2/c3", -1, -1, -1, fmt2_patch);
            check3(near10(m.mean.r, 226) && near10(m.mean.g, 126) && near10(m.mean.b, 76) &&
                       m.lit > 0.95,
                   "F24 leg2a fmt2 .w-mad synthesises RGB from alpha channel");
          }
          {
            // Same form x iColor0 tint (391A COLOR path, white force off).
            const uint32_t ps_fmt2_color = make_ps24(
                {kInterpTex0, kInterpColor0},
                {tfetch(1, 0),
                 alu(3, false, 0xF, 11, {1, true, 0x1B}, {2, false}, {3, false}),
                 alu(0, true, 0xF, 1, {3, true}, {2, true}, {2, true})},  // oC0 = r3 * iColor0
                {true, false, false});
            check3(ps_fmt2_color != 0, "F24 leg2a fmt2+iColor PS record created");
            F24Result m = f24_draw(ps_fmt2_color, make_decl(kD3dColorType, 24), vs_color_va,
                                   make_vb(0x0803F800, 24, 24, kTintWord), 24, kF24Fmt2Va, {},
                                   "F24 leg2a fmt2 .w-mad x iColor0 tint", -1, -1, -1, fmt2_patch);
            check3(m.mean.r > 180 && m.mean.g > 40 && m.mean.g < 90 && m.mean.b < 45,
                   "F24 leg2a fmt2 .w-mad x tint keeps RGB ratios");
          }

          // ---- Leg 2b: BC3 AAAA atlas x iColor1 white (8A85 shape) ----
          {
            const uint32_t vs_color1 = make_vs24(
                {1, 0x5002, 0xA003, 0x1A004},        // pos, uv, color0, color1 elements
                {0x50, 0x1A0, 0x2A1},                // oTex0, oColor0, oColor1
                {kVfetchPos, kVfetchUv, kVfetchColor, kVfetchColor1,
                 mov(62, true, 0xF, {1, true}),      // oPos = r1
                 mov(0, true, 0xF, {2, true}),       // oTexCoord0 = r2
                 mov(1, true, 0xF, {3, true}),       // oColor0 = r3
                 mov(2, true, 0xF, {4, true})},      // oColor1 = r4
                {true, true, true, true, false, false, false, false});
            check3(vs_color1 != 0, "F24 leg2b COLOR1 VS record created (translated)");
            GuestVertexElement elements[4]{};
            auto add_el = [&](uint32_t i, uint32_t offset, uint32_t type, uint8_t usage,
                              uint8_t index) {
              elements[i].Stream = 0;
              elements[i].Offset = uint16_t(offset);
              elements[i].Type = type;
              elements[i].Usage = usage;
              elements[i].UsageIndex = index;
            };
            add_el(0, 0, FetchDeclType(57, false, false), 0, 0);
            add_el(1, 12, FetchDeclType(37, false, false), 5, 0);
            add_el(2, 20, kD3dColorType, 10, 0);
            add_el(3, 24, kD3dColorType, 10, 1);
            uint32_t decl_color1 = 0;
            {
              std::lock_guard lock(s.mutex);
              decl_color1 = CreateDeclarationRecordForHost(elements, 4);
            }
            const uint32_t vb = 0x0803E000;
            const float pos[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
            const float uv[6][2] = {{0, 1}, {1, 1}, {0, 0}, {0, 0}, {1, 1}, {1, 0}};
            for (uint32_t i = 0; i < 6; ++i) {
              const uint32_t base = vb + i * 28;
              putf(base + 0, pos[i][0]);
              putf(base + 4, pos[i][1]);
              putf(base + 8, 0.0f);
              putf(base + 12, uv[i][0]);
              putf(base + 16, uv[i][1]);
              put32(base + 20, 0x00000000);   // COLOR0 zero (8A85 guest shape)
              put32(base + 24, 0x99FFFFFF);   // COLOR1 white, alpha 0.6
            }
            const uint32_t ps_bc3_color1 = make_ps24(
                {kInterpTex0, kInterpColor1},
                {tfetch(1, 0), alu(0, true, 0xF, 1, {1, true}, {2, true}, {2, true})},
                {true, false});
            check3(ps_bc3_color1 != 0, "F24 leg2b BC3 x iColor1 PS record created");
            F24Result m = f24_draw(ps_bc3_color1, decl_color1, vs_color1, vb, 28, kBc3SmallVa,
                                   {}, "F24 leg2b BC3 AAAA x iColor1 white", -1, -1, -1, nullptr);
            check3(m.mean.r > 180 && near10(m.mean.g, m.mean.r) && near10(m.mean.b, m.mean.r) &&
                       m.lit > 0.95,
                   "F24 leg2b BC3 AAAA x iColor1 = grey atlas lit");
          }

          // ---- Leg 2c: bind-less iColor, color-white on/off (3BA4/5CDE) ----
          const uint32_t ps_icolor = make_ps24({kInterpTex0, kInterpColor0},
                                               {mov(0, true, 0xF, {2, true})}, {false});
          check3(ps_icolor != 0, "F24 leg2c iColor-only PS record created");
          {
            setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);  // color-white force ON
            F24Result m = f24_draw(ps_icolor, make_decl(0, 0), vs_color_va,
                                   make_vb(0x0803D800, 20, 0, 0), 20, 0, {},
                                   "F24 leg2c bind-less iColor, white force ON", -1, -1, -1,
                                   nullptr);
            check3(m.mean.r > 240 && m.mean.g > 240 && m.mean.b > 240 && m.lit > 0.98,
                   "F24 leg2c white slot17 iColor = white fullscreen");
            unsetenv("TW2_FLAG_tw2_color_white_txt");  // force OFF
            F24Result t = f24_draw(ps_icolor, make_decl(kD3dColorType, 24), vs_color_va,
                                   make_vb(0x0803D000, 24, 24, kTintWord), 24, 0, {},
                                   "F24 leg2c bind-less iColor tint, force OFF", -1, -1, -1,
                                   nullptr);
            check3(t.mean.r > 240 && near10(t.mean.g, 128) && near10(t.mean.b, 64),
                   "F24 leg2c guest COLOR tint reaches oC0 (force off)");
            F24Result z = f24_draw(ps_icolor, make_decl(kD3dColorType, 24), vs_color_va,
                                   make_vb(0x0803C800, 24, 24, 0), 24, 0, {},
                                   "F24 leg2c bind-less iColor zero control", -1, -1, -1,
                                   nullptr);
            check3(z.mean.r < 12 && z.mean.g < 12 && z.mean.b < 12,
                   "F24 leg2c zero COLOR black control (assert can fail)");
          }

          // ---- Leg 3: coverage transform, prim-4 UI shapes ----
          // screen_space (VteControl 0), depth_control 760/764 (test and
          // stencil off), passthrough blend, white slot 17. Positions
          // are guest pixel/virtual space; the VS epilogue (and for the
          // virtual shapes a VS-constant mad, 12C5-shaped) must land
          // fragments inside 1280x720.
          auto make_quad_vb = [&](uint32_t va, float x0, float y0, float x1, float y1) {
            const float pos[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x0, y1}, {x1, y0}, {x1, y1}};
            const float uv[6][2] = {{0, 1}, {1, 1}, {0, 0}, {0, 0}, {1, 1}, {1, 0}};
            for (uint32_t i = 0; i < 6; ++i) {
              const uint32_t base = va + i * 20;
              putf(base + 0, pos[i][0]);
              putf(base + 4, pos[i][1]);
              putf(base + 8, 0.0f);
              putf(base + 12, uv[i][0]);
              putf(base + 16, uv[i][1]);
            }
            return va;
          };
          const uint32_t vs_virtual = make_vs24(
              {1, 0x5002, 0xA003}, {0x50, 0x1A0},
              {kVfetchPos, kVfetchUv, kVfetchColor,
               alu(5, false, 0xF, 11, {1, true}, {0, false}, {1, false}),  // r5 = r1*c0 + c1
               mov(62, true, 0xF, {5, true}), mov(0, true, 0xF, {2, true}),
               mov(1, true, 0xF, {3, true})},
              {true, true, true, false, false, false, false});
          check3(vs_virtual != 0, "F24 leg3 virtual-space VS record created");
          auto virtual_patch = [&](uint8_t *snap) {
            set_vs(snap, 0, 1280.0f / 3200.0f, 720.0f / 2400.0f, 0, 0);
            set_vs(snap, 1, 0, 0, 0, 1);
          };
          {
            setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);  // white slot 17
            // Legacy pixel/virtual-space reading: vte-ndc is default
            // on since 571, so these legs run under its opt-out.
            setenv("TW2_FLAG_tw2_no_vte_ndc_txt", "1", 1);
            const uint32_t decl_ui = make_decl(0, 0);     // pos3+uv2, no COLOR
            F24Result a = f24_draw(ps_icolor, decl_ui, vs_color_va,
                                   make_quad_vb(0x0803B800, -10, -10, 1280, 1280), 20, 0, {},
                                   "F24 leg3 3BA4 pixel quad vc6 dc764", 0x764, 0, 0, nullptr);
            check3(a.lit > 0.98 && a.mean.r > 240,
                   "F24 leg3 3BA4 pixel-space quad covers fullscreen");
            F24Result b = f24_draw(ps_fmt2_mad, decl_ui, vs_virtual,
                                   make_quad_vb(0x0803B000, 0, 0, 3200, 2400), 20, kF24Fmt2Va,
                                   {}, "F24 leg3 B28B virtual 3200x2400 dc760", 0x760, 0, 0,
                                   [&](uint8_t *snap) {
                                     virtual_patch(snap);
                                     fmt2_patch(snap);
                                   });
            check3(b.lit > 0.98 && near10(b.mean.r, 226) && near10(b.mean.g, 126),
                   "F24 leg3 B28B virtual-space quad covers fullscreen");
            F24Result c = f24_draw(ps_icolor, decl_ui, vs_virtual,
                                   make_quad_vb(0x0803A800, 0, 0, 1600, 1200), 20, 0, {},
                                   "F24 leg3 glyph virtual quarter dc760", 0x760, 0, 0,
                                   virtual_patch);
            check3(c.lit > 0.18 && c.lit < 0.32,
                   "F24 leg3 glyph-shape quad lit fraction = quarter screen");
            // Cull/winding diagnostics (census mode_control unknown):
            // printed, not asserted; a zero here with a guest mode in
            // this family would convict winding, no-cull above is the
            // asserted coverage leg.
            for (int64_t mode : {1, 2, 6}) {
              char label[72];
              std::snprintf(label, sizeof(label), "F24 leg3 3BA4 quad mode_control %lld diag",
                            (long long)mode);
              f24_draw(ps_icolor, decl_ui, vs_color_va,
                       make_quad_vb(0x0803B800, -10, -10, 1280, 1280), 20, 0, {}, label, 0x764,
                       0, mode, nullptr);
            }
            unsetenv("TW2_FLAG_tw2_color_white_txt");
          }

          // ---- Leg 4: oC0 output forms from the device log ----
          {
            const uint32_t data = f24_next_data();
            for (uint32_t i = 0; i < 1280u * 720u; ++i) {
              guest[data + i * 4 + 0] = 160;
              guest[data + i * 4 + 1] = 80;
              guest[data + i * 4 + 2] = 40;
              guest[data + i * 4 + 3] = 255;
            }
            const uint32_t tex = make_f24_tex(data, 0);
            // Splat-mul oC0 = r1.xxxx * r2.zzzz (iColor white z=1).
            const uint32_t ps_splat = make_ps24(
                {kInterpTex0, kInterpColor0},
                {tfetch(1, 0),
                 alu(0, true, 0xF, 1, {1, true, 0x6C}, {2, true, 0xC6}, {2, true})},
                {true, false});
            check3(ps_splat != 0, "F24 leg4 splat-mul PS record created");
            F24Result s1 = f24_draw(ps_splat, make_decl(kD3dColorType, 24), vs_color_va,
                                    make_vb(0x0803A000, 24, 24, 0xFFFFFFFF), 24, tex, {},
                                    "F24 leg4 splat-mul r1.xxxx*r2.zzzz", -1, -1, -1, nullptr);
            check3(near10(s1.mean.r, 40) && near10(s1.mean.g, 40) && near10(s1.mean.b, 40),
                   "F24 leg4 splat-mul oC0 grey exact (no lane drop)");
            // Split write oC0.xyz = r1.xyz; oC0.w = 0.0 (c54 zero).
            const uint32_t ps_split = make_ps24(
                {kInterpTex0},
                {tfetch(1, 0), mov(0, true, 0x7, {1, true}), mov(0, true, 0x8, {54, false})},
                {true, false, false});
            check3(ps_split != 0, "F24 leg4 split-write PS record created");
            F24Result s2 = f24_draw(ps_split, decl_va, vs_va, kVbVa, 32, tex, {},
                                    "F24 leg4 split oC0.xyz + oC0.w=0", -1, -1, -1,
                                    [&](uint8_t *snap) { set_ps(snap, 54, 0, 0, 0, 0); });
            const bool rb2 = (near10(s2.mean.r, 160) && near10(s2.mean.b, 40)) ||
                             (near10(s2.mean.r, 40) && near10(s2.mean.b, 160));
            check3(rb2 && near10(s2.mean.g, 80), "F24 leg4 split-write RGB exact");
            // Predicated oC0.w (ps form): setp on green, w written by
            // the predicated branch only; RGB split as above.
            const uint32_t ps_split_pred = make_ps24(
                {kInterpTex0},
                {tfetch(1, 0),
                 alu(6, false, 0xF, 0, {1, true}, {68, false, 0, true}, {68, false}),
                 alu(15, false, 0x1, 22, {66, false}, {6, true, 1}, {66, false}),
                 mov(0, true, 0x7, {1, true}),
                 mov(0, true, 0x8, {55, false}, true, true),
                 mov(0, true, 0x8, {54, false}, true, false)},
                {true, false, false, false, false, false});
            check3(ps_split_pred != 0, "F24 leg4 predicated-w PS record created");
            F24Result s3 = f24_draw(ps_split_pred, decl_va, vs_va, kVbVa, 32, tex, {},
                                    "F24 leg4 split + predicated oC0.w", -1, -1, -1,
                                    [&](uint8_t *snap) {
                                      set_ps(snap, 54, 0, 0, 0, 0);
                                      set_ps(snap, 55, 0, 0, 0, 1);
                                      set_ps(snap, 66, 0, 0, 0, 0);
                                      set_ps(snap, 68, 0, 0.1f, 0, 0);
                                    });
            const bool rb3 = (near10(s3.mean.r, 160) && near10(s3.mean.b, 40)) ||
                             (near10(s3.mean.r, 40) && near10(s3.mean.b, 160));
            check3(rb3 && near10(s3.mean.g, 80),
                   "F24 leg4 predicated oC0.w split RGB exact");
          }
          // ---- Leg 6: Y-flip winding + cull-back (coverage audit) ----
          // VS epilogue maps pixel row 0 to clip y=+1 (deko3d convention)
          // and ComputeViewport returns a positive-height viewport, so on
          // Vulkan framebuffer y is flipped and triangle orientation
          // reverses with no compensation. Guest front-facing (clockwise
          // in window y-down) becomes back-facing under
          // frontFace=CLOCKWISE; cull-back (mode_control 0b110, D3D9
          // default) then culls every prim-4 UI/scene triangle while
          // prim-13 post quads under cull-none land. A/C are red pre-fix
          // and green after the pipeline.cpp frontFace swap on Vulkan;
          // B/D/E are controls/baseline green both ways.
          {
            // draw_and_read with explicit primitive/count (prim-13, vc3).
            auto draw_prim = [&](uint8_t *snap, uint32_t primitive, uint32_t count,
                                 const char *label) {
              bool drew = false;
              PresentImage image;
              {
                std::lock_guard lock(s.mutex);
                const float clear[4] = {1, 0, 0, 1};
                ClearStateLocked(snap, 0x1, nullptr, clear, 1.0f, 0);
                DrawCall call;
                call.primitive = primitive;
                call.count = count;
                drew = DrawStateLocked(snap, call);
                FlushVertexFillsLocked();
                FlushTextureFillsLocked();
                HostSurface *surface = GetHostSurfaceLocked(cur_surface_va);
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
                  image.primary.guest_va = cur_surface_va;
                  image.primary.generation = surface->generation;
                  image.primary.writes = surface->writes;
                  image.primary.samples = 1;
                  image.primary.kind = PresentTargetKind::kDirectRt;
                }
              }
              check3(drew, label);
              Mean m{};
              for (int frame = 0; frame < 4; ++frame) {
                Video::Present(&image);
                m = FrameMean();
              }
              F24Result out;
              out.mean = m;
              std::vector<uint8_t> rgba;
              uint32_t w = 0, h = 0;
              if (LastHeadlessFrame(rgba, w, h) && w && h) {
                uint64_t lit = 0;
                for (size_t i = 0; i < size_t(w) * h; ++i) {
                  const uint8_t *p = &rgba[i * 4];
                  if ((p[0] > 60 || p[1] > 60 || p[2] > 60) && !(p[0] > 200 && p[1] < 20 && p[2] < 20))
                    ++lit;
                }
                out.lit = double(lit) / double(size_t(w) * h);
              }
              std::printf("TIER3 %s mean=%.1f,%.1f,%.1f lit=%.3f max_rgb=%u\n", label, m.r, m.g,
                          m.b, out.lit, m.max_rgb);
              return out;
            };
            auto make_verts_vb = [&](uint32_t va, const std::vector<std::array<float, 2>> &pos) {
              for (uint32_t i = 0; i < pos.size(); ++i) {
                const uint32_t base = va + i * 20;
                putf(base + 0, pos[i][0]);
                putf(base + 4, pos[i][1]);
                putf(base + 8, 0.0f);
                putf(base + 12, pos[i][0] / 1280.0f);
                putf(base + 16, pos[i][1] / 720.0f);
              }
              return va;
            };
            setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);  // white slot 17
            setenv("TW2_FLAG_tw2_no_vte_ndc_txt", "1", 1);  // pixel legs, see leg3
            const uint32_t decl_ui = make_decl(0, 0);
            // Clockwise in window space (y down): TL -> TR -> BL.
            const uint32_t tri_vb = make_verts_vb(0x0803A000, {{0, 0}, {1280, 0}, {0, 720}});
            auto cull_draw = [&](uint32_t vb, uint32_t primitive, uint32_t count, int64_t mode,
                                 const char *label) {
              cur_decl_va = decl_ui;
              cur_vs_va = vs_color_va;
              cur_vb_va = vb;
              cur_stride = 20;
              cur_mask = 0xF;
              cur_surface_va = kSurfaceVa;
              cur_tex_va = 0;
              uint8_t *snap = make_snapshot(ps_icolor, 0x00010001, false);
              snap32(snap, 0x2934 + 0x00, 0x760);        // DepthControl
              snap32(snap, 0x2934 + 0x14, uint32_t(mode));  // ModeControl
              snap32(snap, 0x2934 + 0x18, 0);            // VteControl: screen_space
              return draw_prim(snap, primitive, count, label);
            };
            // A: prim-4 clockwise tri, cull-back + front-clockwise.
            F24Result a = cull_draw(tri_vb, 4, 3, 0b110,
                                    "F24 leg6A prim4 clockwise tri mode110");
            check3(a.lit > 0.4 && a.mean.g > 100,
                   "F24 leg6A cull-back keeps guest front face (Y-flip fix)");
            // B: cull-none control.
            F24Result b = cull_draw(tri_vb, 4, 3, 0, "F24 leg6B prim4 tri cull-none");
            check3(b.lit > 0.4 && b.mean.g > 100,
                   "F24 leg6B cull-none control covers half screen");
            // C: prim-13 quad, same cull state + cull-none.
            const uint32_t quad_vb =
                make_verts_vb(0x08039800, {{0, 0}, {1280, 0}, {1280, 720}, {0, 720}});
            F24Result c1 = cull_draw(quad_vb, 13, 4, 0b110, "F24 leg6C prim13 quad mode110");
            check3(c1.lit > 0.98 && c1.mean.g > 240,
                   "F24 leg6C prim13 quad mode110 covers (cull state, not topology)");
            F24Result c0 = cull_draw(quad_vb, 13, 4, 0, "F24 leg6C prim13 quad cull-none");
            check3(c0.lit > 0.98 && c0.mean.g > 240, "F24 leg6C prim13 cull-none covers");
            // E: orientation baseline. Window tri covers top-left half;
            // the flipped framebuffer/present chain is recorded as-is
            // (frontFace fix must not change orientation).
            {
              std::vector<uint8_t> rgba;
              uint32_t w = 0, h = 0;
              cull_draw(tri_vb, 4, 3, 0, "F24 leg6E orientation tri cull-none");
              double top = 0, bottom = 0;
              if (LastHeadlessFrame(rgba, w, h) && w && h) {
                auto row_lit = [&](uint32_t y) {
                  uint64_t lit = 0;
                  for (uint32_t x = 0; x < w; ++x) {
                    const uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
                    if (p[1] > 100 && p[2] > 100)
                      ++lit;
                  }
                  return double(lit) / w;
                };
                top = row_lit(h / 8);
                bottom = row_lit(h - 1 - h / 8);
              }
              std::printf("TIER3 F24 leg6E orientation top_lit=%.3f bottom_lit=%.3f\n", top,
                          bottom);
              check3(top + bottom > 0.5 && top != bottom,
                     "F24 leg6E asymmetric tri orientation recorded");
            }
            // ---- F30: device-exact vte00 + NDC-scale VS constants ----
            // Build 570 census: mode_control 0, vte 00, screen_scale
            // 1,1 offset .5,.5 on all 46 draws; UI VS constants are
            // NDC-scale (12C5 c0.x=0.0006=2/3200 over virtual
            // 3200x2400 positions), not pixel-scale (0.4). The VS
            // epilogue treats vte00 oPos as pixels, collapsing an
            // NDC quad to a corner. Build 571: inference DEFAULT ON.
            // Leg A is the shipped default (no flag files, sane guest
            // viewport 640/-360 in the snapshot, as SetViewport would
            // leave it); leg B is the tw2-no-vte-ndc.txt opt-out,
            // which must reproduce the 570 collapse exactly; leg C is
            // the pixel-space control with no guest viewport values,
            // which the inference must not touch.
            {
              setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);  // white slot
              unsetenv("TW2_FLAG_tw2_no_vte_ndc_txt");  // shipped default
              const uint32_t decl_ui30 = make_decl(0, 0);
              auto ndc_patch = [&](uint8_t *snap) {
                set_vs(snap, 0, 2.0f / 3200.0f, -2.0f / 2400.0f, 0, 0);
                set_vs(snap, 1, -1, 1, 0, 1);
              };
              F24Result a = f24_draw(ps_icolor, decl_ui30, vs_virtual,
                                     make_quad_vb(0x0803A000, 0, 0, 3200, 2400), 20, 0, {},
                                     "F30 NDC virtual quad vte00 default-on", 0x760, 0, 0,
                                     ndc_patch);
              check3(a.lit > 0.98 && a.mean.r > 240,
                     "F30 vte-ndc default-on restores NDC quad coverage fullscreen");
              setenv("TW2_FLAG_tw2_no_vte_ndc_txt", "1", 1);  // opt-out
              F24Result b = f24_draw(ps_icolor, decl_ui30, vs_virtual,
                                     make_quad_vb(0x0803A000, 0, 0, 3200, 2400), 20, 0, {},
                                     "F30 NDC virtual quad vte00 opt-out", 0x760, 0, 0,
                                     ndc_patch);
              check3(b.lit < 0.01,
                     "F30 tw2-no-vte-ndc opt-out collapses NDC oPos (570 shape)");
              unsetenv("TW2_FLAG_tw2_no_vte_ndc_txt");  // back to default
              auto no_vport = [&](uint8_t *snap) {
                // Zero the guest viewport scale/offset words
                // (ValuesPacket VportXScale..YOffset at 0x28CC+60).
                for (uint32_t i = 0; i < 16; ++i) snap[0x28CC + 60 + i] = 0;
              };
              F24Result c = f24_draw(ps_icolor, decl_ui30, vs_color_va,
                                     make_quad_vb(0x0803B800, -10, -10, 1280, 1280), 20, 0,
                                     {}, "F30 pixel quad no guest viewport default-on", 0x764,
                                     0, 0, no_vport);
              check3(c.lit > 0.98 && c.mean.r > 240,
                     "F30 pixel-space control untouched by vte-ndc inference");
            }
            unsetenv("TW2_FLAG_tw2_color_white_txt");
          }
          cur_surface_va = kSurfaceVa;
        }
        // ---- F18: census PS dump selection (oC0 body line proof) ----
        {
          const char *glsl =
              "vec4 tfetch2D(uint t, uint s, vec2 uv, vec2 offset)\n"
              "vec4 tfetch2D(sampler2D tex, ivec2 size, vec2 uv, vec2 offset) { return "
              "texture(tex, uv + offset / vec2(size)); }\n"
              "#define g_C(i) g_Constants[i]\n"
              "layout(location = 0) out vec4 oC0;\n"
              "\tr2.xyzw = tfetch2D(s0_Texture2DDescriptorIndex, "
              "s0_SamplerDescriptorIndex, r0.xy, float2(0, 0)).xyzw;\n"
              "\tr1.xyzw = g_C(50).xyzw;\n"
              "\toC0.xyzw = r2.xyzw * r1.xyzw;\n"
              "\talphaTest(oC0.w, g_AlphaTestFunc, g_AlphaThreshold);\n";
          const std::vector<std::string> lines = Census2SelectPsGlslLines(glsl);
          bool has_oc = false, has_tfetch = false, has_decl = false;
          for (const std::string &l : lines) {
            std::printf("TIER3 F18 selected: %s\n", l.c_str());
            has_oc |= l.find("oC0.xyzw =") != std::string::npos;
            has_tfetch |= l.find("= tfetch2D(") != std::string::npos;
            has_decl |= l.find("out vec4 oC0") != std::string::npos ||
                        l.find("#define") != std::string::npos ||
                        l.starts_with("vec4 tfetch");
          }
          check3(has_oc, "F18 census dump selects oC0 assignment body line");
          check3(has_tfetch, "F18 census dump selects tfetch call body line");
          check3(!has_decl, "F18 census dump excludes translator declarations");
          check3(lines.size() <= kCensus2PsDumpLines, "F18 census dump line cap held");
        }
        // ---- F25: separate VS/PS float-constants descriptor sets ----
        // Structural engagement proof only (F21-style): lavapipe consumes
        // dynamic UBOs correctly either way, so this cannot convict the
        // Turnip same-object sub-theory of VS-constants-zero. Pre-fix, the
        // VS (set 1) and PS (set 2) binds took the same chunk object
        // (chunk.float_constants_set) whenever both allocations landed in
        // one chunk, which is the steady state; the distinctness assert
        // below is red by construction on that code. Consumption through
        // the separate sets is covered by F13/F24 running after/before in
        // this same harness (real draws, exact constants).
        {
          std::lock_guard lock(s.mutex);
          UploadAllocation a = Video::UploadsLocked().AllocateWithRoom(
              256, kFloatConstantsUboBytes, 256);
          UploadAllocation b = Video::UploadsLocked().AllocateWithRoom(
              256, kFloatConstantsUboBytes, 256);
          check3(bool(a) && bool(b), "F25 constant allocations from upload ring");
          check3(a.ref.ref == b.ref.ref,
                 "F25 both allocations in one chunk (steady-state shape)");
          check3(a.float_constants_set_vs && a.float_constants_set_ps &&
                     a.shared_constants_set,
                 "F25 VS/PS/shared constant sets all present");
          check3(a.float_constants_set_vs != a.float_constants_set_ps,
                 "F25 VS and PS float constants use distinct descriptor sets");
          check3(a.float_constants_set_vs != a.shared_constants_set &&
                     a.float_constants_set_ps != a.shared_constants_set,
                 "F25 shared constants set distinct from VS/PS sets");
          check3(a.float_constants_set_vs == b.float_constants_set_vs &&
                     a.float_constants_set_ps == b.float_constants_set_ps,
                 "F25 per-chunk VS/PS sets stable across allocations");
          std::printf("TIER3 F25 vs_set=%p ps_set=%p shared_set=%p\n",
                      static_cast<void *>(a.float_constants_set_vs),
                      static_cast<void *>(a.float_constants_set_ps),
                      static_cast<void *>(a.shared_constants_set));
        }
        // ---- F26: BC3 atlas decoder + alpha-mask decision ----
        // Device shape: 256x256 mask atlas tiled=1 endian=1 (8in16),
        // colour endpoints zero, alpha dense, AAAA view; sibling 128x128
        // atlases colour-present identity. Fixtures: (a) mask-by-design
        // tiled/endian1, (b) colour-present tiled/endian1, (c) swapped
        // halves (decoder only: shape heuristic, both means reported),
        // (d) colour index bytes nonzero over zero endpoints -- decoded
        // RGB is exactly 0, so this IS a mask; the raw bc3-halves count
        // calls it colour-present and withholds AAAA (red pre-fix),
        // (e) extent/pitch bounds: extent 0 unreadable, short extent
        // skips out-of-bounds blocks instead of walking unchecked.
        {
          auto tiled_off = [](uint32_t x, uint32_t y, uint32_t pitch_blocks) {
            auto align_mask = [](uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); };
            const uint32_t tiles_per_row = align_mask(pitch_blocks, 32) >> 5;
            const uint32_t shift = 4 + 6;  // log2(16-byte BC3 block) + 6
            const uint32_t tile = (((x >> 5) + (y >> 5) * tiles_per_row) << shift) & 0x1FFFFFFFu;
            const uint32_t micro = (((x & 7) + ((y << 2) & 0x18)) << shift) >> 6;
            const uint32_t a = 2 * (tile + (micro & ~0xFu)) + (micro & 0xF) +
                               (((y >> 3) & 1) << shift) + ((y & 1) << 4);
            const uint32_t b = ((2 * ((x >> 3) + ((y >> 2) & 2))) & 6) + ((y >> 4) & 1);
            return ((b & 1) << 11) + (((a >> 6) & 7) << 8) + ((b & ~1u) << 5) +
                   ((a & ~0x1FFu) << 3) + (a & 0x3F);
          };
          // Logical BC3 block -> guest storage (endian 1 = swap each
          // 16-bit pair, the 8in16 the uploader's SwapEndian undoes).
          auto store_block = [&](uint8_t *dst, const uint8_t blk[16], uint32_t endian) {
            for (uint32_t i = 0; i < 16; i += 2) {
              dst[i] = endian == 1 ? blk[i + 1] : blk[i];
              dst[i + 1] = endian == 1 ? blk[i] : blk[i + 1];
            }
          };
          auto make_bc3_atlas = [&](uint32_t va, uint32_t data_va, const uint8_t blk[16],
                                    bool tiled, uint32_t endian) {
            constexpr uint32_t kW = 64, kH = 64;
            std::memset(guest + data_va, 0, 0x10000);
            for (uint32_t y = 0; y < kH / 4; ++y)
              for (uint32_t x = 0; x < kW / 4; ++x) {
                const uint32_t off = tiled ? tiled_off(x, y, kW / 4) : (y * (kW / 4) + x) * 16;
                store_block(guest + data_va + off, blk, endian);
              }
            put32(va + 0x00, 0x100000 | 3);
            put32(va + 0x04, 1);
            put32(va + 0x1C + 0,
                  2 | (2u << 10) | (2u << 13) | (2u << 16) | ((kW / 32) << 22) | (tiled ? 1u << 31 : 0u));
            put32(va + 0x1C + 4, 20 | (endian << 6) | (data_va & ~0xFFFu));
            put32(va + 0x1C + 8, (kW - 1) | ((kH - 1) << 13));
            put32(va + 0x1C + 12, (0x688u << 1) | (1u << 19) | (1u << 21) | (2u << 23));
            put32(va + 0x1C + 16, 0);
            put32(va + 0x1C + 20, 1u << 9);
            return va;
          };
          uint32_t f26_va = 0x08070000, f26_data = 0x18000000;
          auto next_atlas = [&](const uint8_t blk[16], bool tiled, uint32_t endian) {
            const uint32_t va = make_bc3_atlas(f26_va, f26_data, blk, tiled, endian);
            f26_va += 0x1000;
            f26_data += 0x100000;
            return va;
          };
          auto report = [&](const char *label, const Bc3AtlasReport &r) {
            std::printf("TIER3 F26 %s verdict=%s sampled=%u oob=%u colour_ep_zero=%u "
                        "alpha_ep_zero=%u colour_idx_nz=%u alpha_tex_nz=%u/%u mean=%.1f,%.1f,%.1f,%.1f "
                        "swapped=%.1f,%.1f,%.1f,%.1f first a=%u,%u c=%04X,%04X\n",
                        label, Bc3AtlasVerdictName(r.verdict), r.sampled, r.skipped_oob,
                        r.colour_ep_zero, r.alpha_ep_zero, r.colour_index_nonzero,
                        r.alpha_texels_nonzero, r.texels, r.mean_r, r.mean_g, r.mean_b, r.mean_a,
                        r.swapped_mean_r, r.swapped_mean_g, r.swapped_mean_b, r.swapped_mean_a,
                        r.first_a0, r.first_a1, r.first_c0, r.first_c1);
          };
          // (a) Mask by design: alpha endpoints 238, colour half zero.
          const uint8_t mask_blk[16] = {238, 238, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
          const uint32_t mask_data = f26_data;
          const uint32_t mask_va = next_atlas(mask_blk, true, 1);
          {
            const Bc3AtlasReport r =
                DecodeBc3AtlasBlocks(guest + mask_data, 0x10000, 64, 64, 64, true, 1);
            report("mask tiled endian1", r);
            check3(r.verdict == Bc3AtlasVerdict::MaskByDesign && r.sampled == 256 &&
                       r.colour_ep_zero == 256 && Near(r.mean_a, 238) && r.mean_r == 0,
                   "F26 decoder mask-by-design (tiled, endian 8in16)");
            Mean m = run_case("F26 mask atlas tiled endian1 x white COLOR",
                              make_decl(kD3dColorType, 24),
                              make_vb(0x0803FC00, 24, 24, 0xFFFFFFFF), 24, mask_va, 0x07010706);
            check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r),
                   "F26 mask atlas gets AAAA grey (tiled, endian 8in16)");
          }
          // (b) Colour present: red endpoints 0xF800, alpha 255.
          const uint8_t colour_blk[16] = {255, 255, 0, 0, 0, 0, 0, 0,
                                          0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
          const uint32_t colour_data = f26_data;
          const uint32_t colour_va = next_atlas(colour_blk, true, 1);
          {
            const Bc3AtlasReport r =
                DecodeBc3AtlasBlocks(guest + colour_data, 0x10000, 64, 64, 64, true, 1);
            report("colour tiled endian1", r);
            check3(r.verdict == Bc3AtlasVerdict::ColourPresent && r.colour_ep_zero == 0 &&
                       r.first_c0 == 0xF800 && Near(r.mean_r, 255) && r.mean_g == 0,
                   "F26 decoder colour-present endpoints endian-corrected");
            Mean m = run_case("F26 colour atlas tiled endian1 x white COLOR",
                              make_decl(kD3dColorType, 24),
                              make_vb(0x0803FC00, 24, 24, 0xFFFFFFFF), 24, colour_va, 0x07010706);
            check3(m.r > 200 && m.g < 60 && m.b < 60,
                   "F26 colour atlas identity red, no AAAA (tiled, endian 8in16)");
          }
          // (c) Swapped halves: colour block first, alpha block second.
          const uint8_t swapped_blk[16] = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0,
                                           238, 238, 0, 0, 0, 0, 0, 0};
          const uint32_t swapped_data = f26_data;
          next_atlas(swapped_blk, false, 0);
          {
            const Bc3AtlasReport r =
                DecodeBc3AtlasBlocks(guest + swapped_data, 0x10000, 64, 64, 64, false, 0);
            report("swapped halves", r);
            check3(r.verdict == Bc3AtlasVerdict::SwappedHalvesSuspect &&
                       Near(r.swapped_mean_r, 255) && Near(r.swapped_mean_a, 238),
                   "F26 decoder swapped-halves suspect, swapped mean is the picture");
          }
          // (d) Index noise over zero colour endpoints: still a mask.
          const uint8_t noise_blk[16] = {238, 238, 0, 0, 0, 0, 0, 0,
                                         0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF};
          const uint32_t noise_data = f26_data;
          const uint32_t noise_va = next_atlas(noise_blk, false, 0);
          {
            const Bc3AtlasReport r =
                DecodeBc3AtlasBlocks(guest + noise_data, 0x10000, 64, 64, 64, false, 0);
            report("index-noise mask", r);
            check3(r.verdict == Bc3AtlasVerdict::MaskByDesign && r.colour_index_nonzero == 256 &&
                       r.mean_r == 0 && Near(r.mean_a, 238),
                   "F26 decoder index-noise over zero endpoints is mask-by-design");
            Mean m = run_case("F26 index-noise mask x white COLOR",
                              make_decl(kD3dColorType, 24),
                              make_vb(0x0803FC00, 24, 24, 0xFFFFFFFF), 24, noise_va, 0x07010706);
            check3(m.r > 150 && Near(m.g, m.r) && Near(m.b, m.r),
                   "F26 index-noise mask gets AAAA grey (decoder mask decision)");
          }
          // (e) Bounds: extent 0 unreadable; short extent skips OOB;
          // pitch wider than width is honoured in the linear walk.
          {
            const Bc3AtlasReport zero =
                DecodeBc3AtlasBlocks(guest + mask_data, 0, 64, 64, 64, true, 1);
            const Bc3AtlasReport short_extent =
                DecodeBc3AtlasBlocks(guest + noise_data, 16, 64, 64, 64, false, 0);
            report("short extent", short_extent);
            check3(zero.verdict == Bc3AtlasVerdict::Unreadable && zero.sampled == 0,
                   "F26 decoder extent 0 is unreadable, never unchecked");
            check3(short_extent.sampled == 1 && short_extent.skipped_oob == 255,
                   "F26 decoder short extent bounds the walk");
            // 64 wide in a 128 pitch: mask blocks only in the first
            // 16 block columns; a pitch-blind walk would read the
            // zero padding as empty blocks and dilute the verdict.
            static uint8_t pitch_buf[32 * 16 * 16];
            std::memset(pitch_buf, 0, sizeof(pitch_buf));
            for (uint32_t y = 0; y < 16; ++y)
              for (uint32_t x = 0; x < 16; ++x)
                std::memcpy(pitch_buf + (y * 32 + x) * 16, mask_blk, 16);
            const Bc3AtlasReport pitched =
                DecodeBc3AtlasBlocks(pitch_buf, sizeof(pitch_buf), 64, 64, 128, false, 0);
            report("pitch 128", pitched);
            check3(pitched.verdict == Bc3AtlasVerdict::MaskByDesign && pitched.sampled == 256,
                   "F26 decoder linear walk honours pitch over width");
          }
          // (f) Sparse glyph atlas, the build-569 device shape: the main
          // 256x256 UI atlas decoded colour_ep_zero 4096/4096, alpha
          // texels nonzero 23904/65536 (36%), mean alpha 21.6 -- a font
          // atlas is mostly empty by design, so an alpha-density gate
          // (>50% texels) classified it indecisive and withheld the AAAA
          // view 566 had applied (eff_swz 688, glyphs RGB 0). Colour
          // endpoints all zero means decoded RGB is exactly 0 at every
          // texel whatever the alpha density: that is a mask. Block:
          // alpha endpoints 0/64 (a0<=a1 form), 6 of 16 texels at
          // index 1 (alpha 64), the rest index 0 (alpha 0): mean
          // alpha 24, nonzero 37.5%.
          // Drawn through the censused UI vertex shape -- stride 12,
          // packed 16_16 signed-integer POSITION at offset 0, COLOR0
          // guest-zero at 4, COLOR1 white at 8, no TEXCOORD (UV reads
          // the zero stream, texel (0,0) alpha 64) -- so coverage of
          // the packed-position prim-4 quad is asserted with the mask.
          {
            // Device 569 runs color-white ON: guest COLOR0 is zero and
            // the white slot replaces it. F24 left the opt-out flag set
            // in this process, which made every guest-zero-COLOR0 leg
            // here write black fragments (coverage was fine) -- match
            // the device, and restore the flag for F28 after.
            setenv("TW2_FLAG_tw2_color_white_txt", "1", 1);
            uint8_t sparse_blk[16] = {};
            sparse_blk[1] = 64;  // a1; a0 = 0
            uint64_t alpha_idx = 0;
            for (uint32_t t = 0; t < 6; ++t)
              alpha_idx |= uint64_t(1) << (3 * t);
            for (uint32_t i = 0; i < 6; ++i)
              sparse_blk[2 + i] = uint8_t(alpha_idx >> (8 * i));
            const uint32_t sparse_data = f26_data;
            const uint32_t sparse_va = next_atlas(sparse_blk, false, 0);
            const Bc3AtlasReport r =
                DecodeBc3AtlasBlocks(guest + sparse_data, 0x10000, 64, 64, 64, false, 0);
            report("sparse glyph mask", r);
            check3(r.verdict == Bc3AtlasVerdict::MaskByDesign && r.colour_ep_zero == 256 &&
                       r.alpha_texels_nonzero == 256 * 6 && !r.AlphaDense() && r.mean_r == 0 &&
                       Near(r.mean_a, 24),
                   "F26 decoder sparse glyph atlas is mask-by-design (569 shape)");
            uint32_t packed_decl = 0;
            {
              GuestVertexElement elements[3]{};
              elements[0].Stream = 0; elements[0].Offset = 0;
              elements[0].Type = FetchDeclType(25, true, true);  // 16_16 signed int
              elements[0].Usage = 0; elements[0].UsageIndex = 0;
              elements[1].Stream = 0; elements[1].Offset = 4;
              elements[1].Type = kD3dColorType;
              elements[1].Usage = 10; elements[1].UsageIndex = 0;
              elements[2].Stream = 0; elements[2].Offset = 8;
              elements[2].Type = kD3dColorType;
              elements[2].Usage = 10; elements[2].UsageIndex = 1;
              std::lock_guard lock(s.mutex);
              packed_decl = CreateDeclarationRecordForHost(elements, 3);
            }
            const int16_t pos[6][2] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};
            for (uint32_t i = 0; i < 6; ++i) {
              const uint32_t base = 0x0803FC00 + i * 12;
              // Packed components count from the low bits of the
              // endian-swapped word (vertex_format ExpandElement).
              put32(base + 0, uint32_t(uint16_t(pos[i][0])) |
                                  (uint32_t(uint16_t(pos[i][1])) << 16));
              put32(base + 4, 0);           // COLOR0 guest zero (census shape)
              put32(base + 8, 0xFFFFFFFF);  // COLOR1 white
            }
            // Isolation legs: sparse atlas through the standard
            // pos3+uv2+color decl (atlas bind/AAAA alone), and the
            // packed decl against the dense mask atlas (packed
            // position coverage alone, UV zero -> texel alpha 238).
            {
              Mean ms = run_case("F26 sparse glyph mask standard decl",
                                 make_decl(kD3dColorType, 24),
                                 make_vb(0x0803F800, 24, 24, 0xFFFFFFFF), 24, sparse_va,
                                 0x07010706);
              check3(ms.r > 12 && ms.r < 80 && ms.g > 0.7 * ms.r && ms.b > 0.7 * ms.r,
                     "F26 sparse mask AAAA through standard decl");
              Mean p = run_case("F26 dense mask packed-pos stride12", packed_decl,
                                0x0803FC00, 12, mask_va, 0x07010706);
              check3(p.r > 150 && Near(p.g, p.r) && Near(p.b, p.r),
                     "F26 packed position covers (dense mask)");
              // Split the packed shape: (A) packed pos + TEXCOORD +
              // COLOR0 stride16, (B) float pos2 + COLOR0 + COLOR1
              // stride16 (no TEXCOORD), (C) packed pos + COLOR0
              // stride8. Whichever leg blacks names the broken piece.
              auto custom_decl = [&](const GuestVertexElement *els, uint32_t n) {
                std::lock_guard lock(s.mutex);
                return CreateDeclarationRecordForHost(els, n);
              };
              auto el = [](uint32_t off, uint32_t type, uint8_t usage, uint8_t idx) {
                GuestVertexElement e{};
                e.Stream = 0; e.Offset = uint16_t(off); e.Type = type;
                e.Usage = usage; e.UsageIndex = idx;
                return e;
              };
              const float uv[6][2] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};
              {
                GuestVertexElement els[3] = {
                    el(0, FetchDeclType(25, true, true), 0, 0),
                    el(4, FetchDeclType(37, false, false), 5, 0),
                    el(12, kD3dColorType, 10, 0)};
                for (uint32_t i = 0; i < 6; ++i) {
                  const uint32_t base = 0x0803F400 + i * 16;
                  put32(base + 0, uint32_t(uint16_t(pos[i][0])) |
                                      (uint32_t(uint16_t(pos[i][1])) << 16));
                  putf(base + 4, uv[i][0]); putf(base + 8, uv[i][1]);
                  put32(base + 12, 0xFFFFFFFF);
                }
                Mean a = run_case("F26 dense mask packed-pos+uv stride16",
                                  custom_decl(els, 3), 0x0803F400, 16, mask_va,
                                  0x07010706);
                check3(a.r > 150 && Near(a.g, a.r),
                       "F26 packed pos + texcoord covers");
              }
              {
                GuestVertexElement els[3] = {
                    el(0, FetchDeclType(37, false, false), 0, 0),
                    el(8, kD3dColorType, 10, 0),
                    el(12, kD3dColorType, 10, 1)};
                for (uint32_t i = 0; i < 6; ++i) {
                  const uint32_t base = 0x0803F000 + i * 16;
                  putf(base + 0, float(pos[i][0])); putf(base + 4, float(pos[i][1]));
                  put32(base + 8, 0);
                  put32(base + 12, 0xFFFFFFFF);
                }
                Mean b = run_case("F26 dense mask float-pos color0+1 stride16",
                                  custom_decl(els, 3), 0x0803F000, 16, mask_va,
                                  0x07010706);
                check3(b.r > 150 && Near(b.g, b.r),
                       "F26 float pos + color0/1, no texcoord, covers");
              }
              {
                GuestVertexElement els[2] = {
                    el(0, FetchDeclType(25, true, true), 0, 0),
                    el(4, kD3dColorType, 10, 0)};
                for (uint32_t i = 0; i < 6; ++i) {
                  const uint32_t base = 0x0803EC00 + i * 8;
                  put32(base + 0, uint32_t(uint16_t(pos[i][0])) |
                                      (uint32_t(uint16_t(pos[i][1])) << 16));
                  put32(base + 4, 0xFFFFFFFF);
                }
                Mean c = run_case("F26 dense mask packed-pos+color0 stride8",
                                  custom_decl(els, 2), 0x0803EC00, 8, mask_va,
                                  0x07010706);
                check3(c.r > 150 && Near(c.g, c.r),
                       "F26 packed pos + color0 covers");
              }
            }
            Mean m = run_case("F26 sparse glyph mask packed-pos stride12",
                              packed_decl, 0x0803FC00, 12, sparse_va, 0x07010706);
            check3(m.r > 35 && m.r < 160 && m.g > 0.7 * m.r && m.b > 0.7 * m.r,
                   "F26 sparse mask gets AAAA + packed position covers");
            unsetenv("TW2_FLAG_tw2_color_white_txt");
          }
        }
        // ---- F28: clean picture path, slice 1 (composed frame) ----
        // Design: CLEAN_PICTURE_PATH.md / clean_picture_path.h. One
        // frame, no clear/present between draws: prim-13 composite
        // sampling the movie dedicated child (F27) after a black
        // resolve + new seq (F20), then prim-4 textured UI quad over
        // the left half sampling a fresh BC3 mask atlas (decoder
        // verdict asserted on the guest bytes, F26) first bound
        // mid-frame (slot write + rebind asserted, F21). Both draws
        // guest-clockwise under cull-back mode110 (frontFace swap,
        // F24 leg6). Region asserts separate the legs: culled UI,
        // black movie, and culled composite fail differently.
        {
          setenv("TW2_FLAG_tw2_no_vte_ndc_txt", "1", 1);  // pixel legs, see F24 leg3
          const uint32_t kCleanGateVa = f19_va;  // F20/F27 movie VA
          constexpr uint32_t kCleanAtlasVa = 0x08080000;
          constexpr uint32_t kCleanAtlasData = 0x1A000000;
          make_bc3(kCleanAtlasVa, kCleanAtlasData, 64, 64);
          {
            const Bc3AtlasReport r = DecodeBc3AtlasBlocks(
                guest + kCleanAtlasData, 4096, 64, 64, 64, false, 0);
            std::printf("TIER3 F28 atlas verdict=%s mean=%.1f,%.1f,%.1f,%.1f\n",
                        Bc3AtlasVerdictName(r.verdict), r.mean_r, r.mean_g, r.mean_b, r.mean_a);
            check3(r.verdict == Bc3AtlasVerdict::MaskByDesign && r.mean_r == 0 &&
                       Near(r.mean_a, 238),
                   "F28 BC3 decoder mask-by-design on slice atlas bytes");
          }
          // Screen-space VBs, guest-clockwise (window y-down).
          // Composite prim-13 quad: F24 leg6 order, stride20 pos3+uv.
          constexpr uint32_t kCleanCompVb = 0x0803FD00;
          {
            const float pos[4][2] = {{0, 0}, {1280, 0}, {1280, 720}, {0, 720}};
            for (uint32_t i = 0; i < 4; ++i) {
              const uint32_t base = kCleanCompVb + i * 20;
              putf(base + 0, pos[i][0]); putf(base + 4, pos[i][1]); putf(base + 8, 0.0f);
              putf(base + 12, pos[i][0] / 1280.0f); putf(base + 16, pos[i][1] / 720.0f);
            }
          }
          // UI prim-4 left-half quad: stride24 pos3+uv+COLOR tint.
          constexpr uint32_t kCleanUiVb = 0x0803FE00;
          {
            const float pos[6][2] = {{0, 0}, {640, 0}, {0, 720},
                                     {0, 720}, {640, 0}, {640, 720}};
            for (uint32_t i = 0; i < 6; ++i) {
              const uint32_t base = kCleanUiVb + i * 24;
              putf(base + 0, pos[i][0]); putf(base + 4, pos[i][1]); putf(base + 8, 0.0f);
              putf(base + 12, pos[i][0] / 640.0f); putf(base + 16, pos[i][1] / 720.0f);
              put32(base + 20, kTintWord);
            }
          }
          const uint32_t clean_decl_comp = make_decl(0, 0);  // missing COLOR = white
          const uint32_t clean_decl_ui = make_decl(kD3dColorType, 24);
          auto clean_snap = [&](uint32_t blend, uint32_t tex_va, uint32_t decl, uint32_t vb,
                                uint32_t stride) {
            cur_decl_va = decl; cur_vs_va = vs_color_va; cur_tex_va = tex_va;
            cur_vb_va = vb; cur_stride = stride; cur_mask = 0xF;
            cur_surface_va = kSurfaceVa;
            uint8_t *snap = make_snapshot(ps_texcolor_va, blend, true);
            auto S32 = [&](uint32_t off, uint32_t v) {
              snap[off] = uint8_t(v >> 24); snap[off + 1] = uint8_t(v >> 16);
              snap[off + 2] = uint8_t(v >> 8); snap[off + 3] = uint8_t(v);
            };
            S32(0x2934 + 0x00, 0x760);     // DepthControl (F24 leg6 shape)
            S32(0x2934 + 0x14, 0b110);     // ModeControl cull-back
            S32(0x2934 + 0x18, 0);         // VteControl screen_space
            return snap;
          };
          auto clean_draw = [&](uint8_t *snap, uint32_t primitive, uint32_t count,
                                bool clear_black, const char *label) {
            bool drew = false;
            {
              std::lock_guard lock(s.mutex);
              if (clear_black) {
                const float clear[4] = {0, 0, 0, 1};
                ClearStateLocked(snap, 0x1, nullptr, clear, 1.0f, 0);
              }
              DrawCall call;
              call.primitive = primitive;
              call.count = count;
              drew = DrawStateLocked(snap, call);
              FlushVertexFillsLocked();
              FlushTextureFillsLocked();
            }
            check3(drew, label);
          };
          auto clean_counters = [&]() {
            std::lock_guard lock(s.mutex);
            return std::pair<uint64_t, uint64_t>(s.descriptor_rebinds,
                                                 s.descriptor_slot_writes);
          };
          struct CleanFrame {
            Mean mean;
            clean_picture::Rgb left{}, right{};
            uint64_t rebinds = 0, slot_writes = 0;
            uint32_t fills = 0;
          };
          auto clean_frame = [&](const char *label) {
            const auto before = clean_counters();
            const uint32_t fills_before = g_f20_fill_calls;
            clean_draw(clean_snap(0x00010001, kCleanGateVa, clean_decl_comp, kCleanCompVb, 20),
                       13, 4, true, "F28 prim13 movie composite draw");
            clean_draw(clean_snap(0x07010706, kCleanAtlasVa, clean_decl_ui, kCleanUiVb, 24),
                       4, 6, false, "F28 prim4 textured UI quad draw (no clear)");
            CleanFrame out;
            out.mean = read_surface(kSurfaceVa, label);
            const auto after = clean_counters();
            out.rebinds = after.first - before.first;
            out.slot_writes = after.second - before.second;
            out.fills = g_f20_fill_calls - fills_before;
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            if (LastHeadlessFrame(rgba, w, h) && w && h) {
              uint64_t lsum[3] = {}, rsum[3] = {}, ln = 0, rn = 0;
              for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                  const uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
                  if (x < w / 4) {
                    for (int c = 0; c < 3; ++c) lsum[c] += p[c];
                    ++ln;
                  } else if (x >= 3 * w / 4) {
                    for (int c = 0; c < 3; ++c) rsum[c] += p[c];
                    ++rn;
                  }
                }
              if (ln && rn) {
                out.left = {double(lsum[0]) / ln, double(lsum[1]) / ln, double(lsum[2]) / ln};
                out.right = {double(rsum[0]) / rn, double(rsum[1]) / rn, double(rsum[2]) / rn};
              }
            }
            std::printf("TIER3 F28 %s mean=%.1f,%.1f,%.1f left=%.1f,%.1f,%.1f "
                        "right=%.1f,%.1f,%.1f rebinds=+%llu slot_writes=+%llu fills=+%u\n",
                        label, out.mean.r, out.mean.g, out.mean.b, out.left.r, out.left.g,
                        out.left.b, out.right.r, out.right.g, out.right.b,
                        (unsigned long long)out.rebinds,
                        (unsigned long long)out.slot_writes, out.fills);
            return out;
          };
          // Census order: black resolve overwrites the movie alias,
          // then a new picture seq must re-upload into the child.
          g_f20_seq = 20;
          g_f20_fill_mode = 1;
          draw_const(kSurfaceVa, 0, 0, 0, "F28 black into final (resolve->composite)");
          cur_surface_va = kSurfaceVa;
          resolve_only(make_snapshot(ps_const_va, 0x00010001, false), 0u, kCleanGateVa);
          {
            const CleanFrame f = clean_frame("frame1");
            check3(f.fills > 0, "F28 movie gate fill engaged in composed frame");
            check3(f.slot_writes > 0, "F28 fresh atlas slot written mid-frame");
            check3(f.rebinds > 0, "F28 descriptor rebind-after-write before UI draw");
            check3(clean_picture::NearRgb(f.right.r, f.right.g, f.right.b,
                                          clean_picture::kMovie),
                   "F28 right half = movie composite colour pinned R/B");
            check3(clean_picture::NearRgb(f.left.r, f.left.g, f.left.b,
                                          clean_picture::kUiTinted),
                   "F28 left half = BC3 AAAA x tint UI colour");
            check3(f.left.r > f.right.r + 20,
                   "F28 UI leg visibly over composite (not culled/black)");
            check3(clean_picture::NearRgb(f.mean.r, f.mean.g, f.mean.b,
                                          clean_picture::kFrameMean),
                   "F28 composed frame mean = coloured picture");
          }
          {
            const CleanFrame f = clean_frame("frame2");
            check3(clean_picture::NearRgb(f.mean.r, f.mean.g, f.mean.b,
                                          clean_picture::kFrameMean) &&
                       clean_picture::NearRgb(f.left.r, f.left.g, f.left.b,
                                              clean_picture::kUiTinted) &&
                       clean_picture::NearRgb(f.right.r, f.right.g, f.right.b,
                                              clean_picture::kMovie),
                   "F28 second composed frame holds picture (copy cycle)");
          }
          g_f20_seq = 0;
          g_f20_fill_mode = 0;
          cur_surface_va = kSurfaceVa;
        }
        // ---- F29: clean host composite/UI layer (slice 2) ----
        // 570 stayed black on the normal path and present-movie hid
        // the UI, so slice 2 moves the final composite/UI leg off
        // the guest draw contract entirely: a host-owned 1280x720
        // BGRA layer (producer seam above, movie hand-off shape) is
        // alpha-blended over the presented base by the proven host
        // scan-out pipeline (present_vs/ps + AlphaBlend). No guest
        // VS/PS, constants, descriptor heap, vertex stream or atlas
        // bind is involved in the UI leg. The guest RT here is the
        // device shape: black (then green, to prove transparency
        // shows the base, not a baked backdrop). Producer off must
        // leave the base untouched (no stale overlay).
        {
          auto region = [&](uint32_t x0, uint32_t x1) {
            clean_picture::Rgb out{0, 0, 0};
            std::vector<uint8_t> rgba;
            uint32_t w = 0, h = 0;
            if (!LastHeadlessFrame(rgba, w, h) || !w || !h)
              return out;
            uint64_t sum[3] = {}, n = 0;
            for (uint32_t y = 0; y < h; ++y)
              for (uint32_t x = x0; x < x1 && x < w; ++x) {
                const uint8_t *px = &rgba[(size_t(y) * w + x) * 4];
                for (int c = 0; c < 3; ++c) sum[c] += px[c];
                ++n;
              }
            if (n)
              out = {double(sum[0]) / n, double(sum[1]) / n, double(sum[2]) / n};
            return out;
          };
          auto f29_frame = [&](const char *label) {
            read_surface(kSurfaceVa, label);
            const auto left = region(0, 160);
            const auto mid = region(400, 560);
            const auto right = region(960, 1120);
            std::printf("TIER3 F29 %s left=%.1f,%.1f,%.1f mid=%.1f,%.1f,%.1f "
                        "right=%.1f,%.1f,%.1f fills=%u\n",
                        label, left.r, left.g, left.b, mid.r, mid.g, mid.b,
                        right.r, right.g, right.b, g_f29_fills);
            return std::array<clean_picture::Rgb, 3>{left, mid, right};
          };
          // Device shape: guest RT black, UI only from the host layer.
          draw_const(kSurfaceVa, 0, 0, 0, "F29 black guest RT (device shape)");
          g_f29_seq = 1;
          {
            const auto f = f29_frame("black base + clean UI layer");
            check3(clean_picture::NearRgb(f[0].r, f[0].g, f[0].b,
                                          clean_picture::kCleanUiOpaque),
                   "F29 opaque UI over black guest RT (host composite)");
            check3(clean_picture::NearRgb(f[1].r, f[1].g, f[1].b,
                                          clean_picture::kCleanUiHalfBlack),
                   "F29 alpha-128 UI blends over black base");
            check3(f[2].r < 8 && f[2].g < 8 && f[2].b < 8,
                   "F29 transparent UI shows black base");
          }
          // Transparency is real: same layer over a green base.
          draw_const(kSurfaceVa, 0, 1, 0, "F29 green guest RT");
          g_f29_seq = 2;
          {
            const auto f = f29_frame("green base + clean UI layer");
            check3(clean_picture::NearRgb(f[0].r, f[0].g, f[0].b,
                                          clean_picture::kCleanUiOpaque),
                   "F29 opaque UI replaces green base");
            // Base shape measured in run 67/69: draw_const green lands
            // only in the right region (127), left/mid base is black,
            // so the alpha-128 leg blends over black here too and the
            // transparent leg is the one over lit base.
            check3(clean_picture::NearRgb(f[1].r, f[1].g, f[1].b,
                                          clean_picture::kCleanUiHalfBlack),
                   "F29 alpha-128 UI blends over base (mid)");
            check3(clean_picture::NearRgb(f[2].r, f[2].g, f[2].b,
                                          clean_picture::kCleanBaseGreen),
                   "F29 transparent UI shows green base");
          }
          // Producer off: no stale overlay over the same green base.
          g_f29_seq = 0;
          {
            const auto f = f29_frame("green base, producer off");
            check3(f[0].r < 8 && f[0].g < 8 && f[0].b < 8 && f[1].r < 8 &&
                       f[1].g < 8 && f[1].b < 8 &&
                       clean_picture::NearRgb(f[2].r, f[2].g, f[2].b,
                                              clean_picture::kCleanBaseGreen),
                   "F29 producer off leaves base untouched (no stale UI)");
          }
          cur_surface_va = kSurfaceVa;
        }
        cur_surface_va = kSurfaceVa;
      }
    }
  }

  std::printf("TIER2 %s failures=%d\n", g_failures ? "FAIL" : "PASS", g_failures);
  std::fflush(stdout);
  // Resources are intentionally leaked at exit (video.h); skip teardown.
  std::_Exit(g_failures ? 1 : 0);
}
