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
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/guest/resources.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/render/surfaces.h"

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
          const uint8_t *p = guest + kTexVa + 0x1C + i * 4;
          v = (uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3];
          S32(0x480 + i * 4, v);
        }
      // VertexFetch[17] at 0x480+0x270+17*8: dword0 type1? address, dword1 size/endian
      S32(0x480 + 0x270 + 17 * 8 + 0, 1 | (kVbVa & ~3u));
      S32(0x480 + 0x270 + 17 * 8 + 4, (6u * 32) | 2u);  // size | endian 2 (BE words)
      // PS c0 = magenta opaque at 0x480+0x1300
      SF(0x480 + 0x1300 + 0, 1.0f); SF(0x480 + 0x1300 + 4, 0.0f);
      SF(0x480 + 0x1300 + 8, 1.0f); SF(0x480 + 0x1300 + 12, 1.0f);
      // Destination 0x2880
      S32(0x2880 + 0, 1280); S32(0x2880 + 4, 0);
      S32(0x2880 + 56, 0); S32(0x2880 + 60, 1279 | (719u << 16));
      // Window 0x28C0
      S32(0x28C0 + 0, 0); S32(0x28C0 + 4, 0); S32(0x28C0 + 8, 1279 | (719u << 16));
      // Values 0x28CC
      S32(0x28CC + 0, 0xFFFFFF); S32(0x28CC + 16, 0xF);  // MaxVtxIndx, ColorMask
      SF(0x28CC + 20, 1); SF(0x28CC + 24, 1); SF(0x28CC + 28, 1); SF(0x28CC + 32, 1);
      SF(0x28CC + 56, 0.0f);  // AlphaRef
      SF(0x28CC + 60, 640); SF(0x28CC + 64, 640);
      SF(0x28CC + 68, -360); SF(0x28CC + 72, 360);
      SF(0x28CC + 76, 1); SF(0x28CC + 80, 0);
      // Control 0x2934: Depth0 Blend Color0 Hi0 Clip0 Mode0 Vte0x3F
      S32(0x2934 + 0, 0); S32(0x2934 + 4, blend); S32(0x2934 + 8, 0);
      S32(0x2934 + 24, 0x3F);
      // Bound objects
      S32(0x2FD0, decl_va);
      S32(0x3210, kSurfaceVa);
      S32(0x3224, kVbVa);            // stream source 0 (object va; fetch const rules)
      snap[0x3268] = 8;              // stream stride /4 = 32
      if (bind_texture) S32(0x3278, kTexVa);
      S32(0x330C, ps_va);
      S32(0x3310, vs_va);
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
      Mean m{};
      for (int frame = 0; frame < 4; ++frame) {
        Video::Present(&image);
        m = FrameMean();
      }
      std::printf("TIER3 %s scan-out mean=%.1f,%.1f,%.1f,%.1f\n", label, m.r, m.g, m.b, m.a);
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
  }

  std::printf("TIER2 %s failures=%d\n", g_failures ? "FAIL" : "PASS", g_failures);
  std::fflush(stdout);
  // Resources are intentionally leaked at exit (video.h); skip teardown.
  std::_Exit(g_failures ? 1 : 0);
}
