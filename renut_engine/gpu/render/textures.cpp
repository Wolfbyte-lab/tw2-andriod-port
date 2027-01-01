/**
 * @file    gpu/render/textures.cpp
 */
extern "C" void TW2_PortLog(const char* msg);
extern "C" bool TW2_FlagFilePresent(const char* name);
// Mandate 1231 movement lane: the alpha-mask A/B pair was asked (two
// flag-cache calls) at 7 per-bind sites. Latched once; restart to
// toggle. Default OFF (571 picture) exactly as before.
static bool Tw2AlphaMaskRgbOn() {
  static const bool on = TW2_FlagFilePresent("tw2-alpha-mask-rgb.txt") &&
                         !TW2_FlagFilePresent("tw2-no-alpha-mask-rgb.txt");
  return on;
}
// work1030b (movement): the 2026-12-22 texture-facts probe in
// BindTextureLocked (black-menu era; menu proven since 571) ran
// ungated on every FillTextures memo-miss bind: 32 scattered guest
// reads (16 physical + 16 virtual, 256 B apart) plus
// NoteTextureBound's scan of its 128-entry facts table -- full
// 128 atomic loads over ~80 cache lines once the table fills
// (gameplay binds far more than 128 textures, and a VA outside
// the table scans all of it and inserts nothing), plus a
// facts_seen map probe. Nothing the draw reads is written by any
// of it; the only consumers are the "texture facts" log lines
// and the once-a-second TextureBoundFactsFor snapshot. Default
// OFF now (the Census775 work1018b precedent: verdict collected,
// opt back in), tw2-texture-facts.txt restores it verbatim,
// restart to toggle. Plain byte latch, DiagDraw pattern;
// counter is render-thread only (BindTextureLocked).
bool Tw2TextureFactsOn() {
  static int8_t state = 0;  // 1 on, -1 off, 0 not read yet
  if (state)
    return state > 0;
  const bool on = TW2_FlagFilePresent("tw2-texture-facts.txt");
  state = on ? 1 : -1;
  TW2_PortLog(on ? "[texfacts1030] texture-facts probe ON (tw2-texture-facts.txt present)"
                 : "[texfacts1030] texture-facts probe OFF by default "
                   "(opt in: tw2-texture-facts.txt, restart)");
  return on;
}
unsigned long long g_texfacts1030_skipped = 0;
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/render/writewatch_census.h"  // work1010d shadow census
#include "renut_engine/gpu/render/surfaces.h"  // tw2de (2026-12-28): is the sampled address itself a render target?
#include "src/tw2_gpu_untile.h"  // F46: GPU untile backend/level decisions

#include "renut_engine/frame_timing.h"  // tw2de (2026-11-05, tw2de_diag_vsync_timing: the bookkeeping by part)

#include <algorithm>
#include <cstdio>
#include <string>
#include <fstream>
#include <filesystem>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <xxhash.h>
#include <fmt/format.h>
#include <rex/cvar.h>

#include "renut_engine/gpu/tw2de_renut_tuning.h"

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/gpu_profile.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/log.h"

#include <atomic>
#include <chrono>
#include <map>
#include <condition_variable>
#include <functional>
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/graphics_options.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/backend/video_internal.h"  // tw2de: DumpTextureLocked
#include "cpu/tw2de_texture_sources.h"  // tw2de (2026-10-25): tw2de_diag_texture_sources
#include "cpu/tw2de_glyphs.h"  // tw2de (2026-10-25): the language pack's characters
#include "cpu/tw2de_images.h"  // tw2de (2026-10-25): the language pack's pictures
#include "cpu/tw2de_switch_buttons.h"  // tw2de (2026-10-25): tw2de_switch_buttons

// TW2 (2026-11-12, a test of the green tint): off, a resolve destination whose fetch swizzle does not start with X
// is taken as stored unswapped (the fetch swizzle then exchanges red and blue as written).
REXCVAR_DEFINE_INT32(tw2de_resolve_swap_by_swizzle, 1, "Game/Diagnostics",
                     "A resolve destination whose fetch swizzle's X is not X holds red and blue exchanged (FF XIII's "
                     "rule): 1 every such destination, 0 none, 2 all but the swizzle 60A ones, 3 as 1 and the 16_16_16_16 ones, "
                     "4 as 2 and the 16_16_16_16 ones");
// TW2 (2026-11-12, the green tint): the G-buffer's red is missing for most surfaces (draws sampling the art's DXT1
// textures, while one 64x64 one came out warm); test of the textures' smaller levels: only level 0 made and uploaded.
REXCVAR_DEFINE_BOOL(tw2de_diag_base_level_only, false, "Game/Diagnostics",
                    "TW2 diagnostic (2026-11-12): the game's textures with their first level only (no mipmaps)");
REXCVAR_DEFINE_BOOL(tw2de_dynamic_texture_rows, true, "Game/Enhancements",
                    "TW2 (2026-11-13): a CPU-written (linear, dynamic) texture is uploaded only in the rows whose "
                    "memory pages were written since its last upload (the store cards), not whole every frame. TW2 "
                    "writes two 768x256 RGBA32F textures in turn, 3 MB a frame read, swapped and uploaded. Same texels");
REXCVAR_DEFINE_BOOL(tw2de_diag_tex_made, false, "Game/Diagnostics",
                    "TW2 (2026-11-13): a 10 s summary of the host textures made ([texmade]): how many, by reason, and "
                    "the data (base page) made most often with the header addresses it came under");
REXCVAR_DEFINE_BOOL(tw2de_diag_log, false, "Game/Renut",
                    "tw2de diagnostic: log every new texture ([texnew]) and texture kind, every resolve destination "
                    "([resolvedest]) and memexport stream ([export]), the front buffers and the shadow textures put "
                    "together from resolves");
REXCVAR_DEFINE_BOOL(tw2de_diag_no_export_adopt, false, "Game/Diagnostics",
                    "Diagnostic: a texture made from memexport windows on the GPU is uploaded again from guest memory "
                    "once the results are there, as before 2026-11-05 (textures.cpp, HostTexture::export_adopt)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(tw2de_diag_cpu_untile, false, "Game/Diagnostics",
                    "Diagnostic: tiled textures from guest memory untiled by the CPU, as before 2026-11-05, not by the "
                    "GPU (textures.cpp Upload, draw.cpp UntileFromGuestLocked)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(tw2de_diag_no_texture_park, false, "Game/Diagnostics",
                    "Diagnostic: a host texture replaced at its address is released at once, as before 2026-11-05, not "
                    "kept for its content's return (textures.cpp, ParkLocked)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(tw2de_texture_full_hash, false, "Game/Renut",
                    "tw2de diagnostic: every bound texture's guest bytes hashed in full each frame (besides the "
                    "sampled hash); a change the sampled hash missed is logged ([stale]) and uploaded. Slow");

REXCVAR_DECLARE(double, renut_gpu_profile);
REXCVAR_DEFINE_BOOL(tw2de_lazy_resolve_mips, true, "Game/Enhancements",
                    "tw2de (2026-11-08): the host levels of an upscaled resolve destination (the 1920x1080 "
                    "post-processing textures) made when a draw samples it into a smaller target, not at every resolve "
                    "(most are only sampled 1:1)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);  // tw2de (2026-11-08): backend/gpu_profile.cpp ([mips] report)

namespace renut::gpu {

// tw2de (2026-12-20): the decoded movie picture, defined by the USM hand-off when the build carries FFmpeg. Weak, so
// a build without it links and the bind path simply does nothing.
extern "C" __attribute__((weak)) bool TW2_UsmFillSurface(uint32_t va, uint8_t *dst, uint32_t pitch, uint32_t height, bool tiled, uint32_t endian);
// tw2de (2026-12-21): how many pictures the decoder has produced, so a texture over the movie's surface is uploaded once
// per picture rather than once per bind.
extern "C" __attribute__((weak)) uint64_t TW2_UsmPictureSeq();

namespace {

// Fetch constant bits that describe the texture data (not sampling).
constexpr u32 kDescMask[6] = {
    0xFFC003FFu,  // type, signs, pitch, tiled (not clamp modes)
    0xFFFFFFFFu,  // format, endian, stacked, base address
    0xFFFFFFFFu,  // size
    0x0007FFFFu,  // number format, swizzle, exponent adjust (not filters)
    0x000003FCu,  // mip min / max level
    0xFFFFFE00u,  // dimension, packed mips, mip address (not border color)
};

constexpr uint32_t kMaxTextureSize = 8192;

std::unordered_map<u32, std::unique_ptr<HostTexture>> g_textures;
uint32_t g_mips_pending = 0;  // tw2de (2026-11-08): textures with HostTexture::mips_pending_set
uint64_t g_gen_mips_bytes = 0;  // build 636: resident gen-mips sidecar bytes (capped)

// Recent g_textures entries by VA: BindTextureLocked looks up every texture
// of every draw. The map's nodes stay put until erased (ReleaseHostTextureLocked
// drops the entry here first).
struct TextureMemo {
  u32 va = 0;
  std::unique_ptr<HostTexture> *slot = nullptr;
};
constexpr u32 kTextureMemoBits = 10;
TextureMemo g_texture_memo[1u << kTextureMemoBits];

TextureMemo &TextureMemoFor(u32 texture_va) {
  return g_texture_memo[(texture_va * 0x9E3779B1u) >> (32 - kTextureMemoBits)];
}

// g_textures[texture_va], through the memo.
std::unique_ptr<HostTexture> &TextureSlot(u32 texture_va) {
  TextureMemo &memo = TextureMemoFor(texture_va);
  if (memo.slot && memo.va == texture_va)
    return *memo.slot;
  auto &slot = g_textures[texture_va];
  memo = {texture_va, &slot};
  return slot;
}
// Depth resolve destinations with guest words, by base address (4 KB pages).
std::unordered_map<u32, HostTexture *> g_depth_words;
// The last resolve destination into each base address (4 KB pages): D3D
// textures are views of memory, and a game may resolve through one header and
// sample the same memory through another.
std::unordered_map<u32, HostTexture *> g_resolve_targets;
std::unordered_map<uint64_t, uint32_t> g_samplers;  // sampler key -> slot
std::vector<std::unique_ptr<plume::RenderSampler>> g_sampler_objects;
// Batch 10 (audit M S2): distinct sampler states denied a slot because the
// table was full (each fell back to linear clamp). Counted in
// SamplerSlotUncached, so the SamplerSlotLocked memo means this is distinct
// states, not draws; reported in the memory-report line.
std::atomic<uint64_t> g_sampler_table_full{0};
uint64_t g_frame = 1;

// Resources D3D::UnlockResource was called on since the last bind that
// looked (NoteTextureUnlocked; any thread, hence the lock of its own).
std::mutex g_unlocked_mutex;
std::vector<u32> g_unlocked;

// The bindless table filling up (past kEvictPressureSlots of its slots), or
// video memory nearing the budget the OS gives the process (past
// kEvictMemoryShare of it): host textures not bound or resolved into for
// kEvictIdleFrames go, checked every kEvictCheckFrames, and are made again
// from guest memory if bound later. Resolve destinations hold what only the
// GPU has and wait kEvictIdleGpuFrames. The section pools' textures normally
// go with their memory (ReleaseHostTexturesInMemoryLocked); this catches
// whatever else piles up: at 4K, resolve destinations of levels played
// earlier (2.2 GB of them after a few levels, 2026-10-15), while past the
// budget the OS moves allocations out to system memory and the frame rate
// sinks until it frees them.
constexpr uint64_t kEvictCheckFrames = 120;
constexpr uint64_t kEvictIdleFrames = 600;
constexpr uint64_t kEvictIdleGpuFrames = 3600;
constexpr uint32_t kEvictPressureSlots = kTextureDescriptorCount * 3 / 4;
constexpr double kEvictMemoryShare = 0.85;

// Linear textures (see BindTextureLocked): how often a lock-driven texture
// is checked for writes that went around an unlock, and a dynamic one for
// having stopped changing; how long after an unlock the content is watched;
// and how many checks in a row must see a change to make a texture dynamic.
constexpr uint64_t kLinearVerifyFrames = 30;
constexpr uint64_t kUnlockWatchFrames = 8;
constexpr uint32_t kDynamicChanges = 2;

uint32_t NullSlot(TextureDimension dimension) {
  switch (dimension) {
  case TextureDimension::Tex3D:
    return kNullTexture3DSlot;
  case TextureDimension::Cube:
    return kNullTextureCubeSlot;
  default:
    return kNullTextureSlot;
  }
}

// Host dimension the shaders sample it as: stacked 2D arrays go through the
// 3D table, like tfetch3D reads them.
TextureDimension HostDimension(const TextureFetch &fetch) {
  if (fetch.Dimension() == TextureDimension::Tex2D && fetch.Stacked())
    return TextureDimension::Tex3D;
  if (fetch.Dimension() == TextureDimension::Tex1D)
    return TextureDimension::Tex2D;
  return fetch.Dimension();
}

// Host layers of a stacked texture: a 2D array view takes two at least.
uint32_t StackedLayers(const HostTexture &t) {
  return std::max(t.depth, 2u);
}

bool AllSigned(const TextureFetch &fetch) {
  for (u32 c = 0; c < 4; ++c) {
    if (fetch.Sign(c) != TextureSign::Signed)
      return false;
  }
  return true;
}

plume::RenderSwizzle ViewSwizzle(uint32_t component) {
  switch (component) {
  case 0:
    return plume::RenderSwizzle::R;
  case 1:
    return plume::RenderSwizzle::G;
  case 2:
    return plume::RenderSwizzle::B;
  case 3:
    return plume::RenderSwizzle::A;
  case 4:
    return plume::RenderSwizzle::ZERO;
  default:
    return plume::RenderSwizzle::ONE;
  }
}

// Host formats with a single component.
bool SingleComponent(plume::RenderFormat format) {
  using F = plume::RenderFormat;
  switch (format) {
  case F::R8_UNORM:
  case F::R8_SNORM:
  case F::R16_UNORM:
  case F::R16_SNORM:
  case F::R16_FLOAT:
  case F::R32_FLOAT:
  case F::R32_UINT:
  case F::BC4_UNORM:
  case F::BC4_SNORM:
    return true;
  default:
    return false;
  }
}

// The view mapping of a fetch constant swizzle: which stored component each
// shader component reads (0-3 XYZW, 4 zero, 5 one), with X and Z exchanged
// for content stored so (swap_red_blue, see Create). A one-component format
// fetches its value in every component: the game's depth restore
// (ps_beb4ddc38d3b2df5) writes the W of a depth resolve fetched with the
// identity swizzle as its depth, where a host view has 1.
plume::RenderComponentMapping SwizzleMapping(u32 swizzle, bool swap_red_blue,
                                             plume::RenderFormat format) {
  const bool single = SingleComponent(format);
  auto component = [&](uint32_t c) {
    uint32_t source = (swizzle >> (c * 3)) & 7;
    if (single && source < 4)
      source = 0;
    else if (swap_red_blue && (source == 0 || source == 2))
      source ^= 2;
    return ViewSwizzle(source);
  };
  return plume::RenderComponentMapping(component(0), component(1), component(2), component(3));
}

// tw2de (2026-12-23, black menu): the draw_set texture heap a texture's view belongs to
// (video.cpp WriteTextureSlot): 0 2D, 1 3D volume, 2 cube, 3 2D array (a stacked texture's
// view is a 2D-array view, sampled through g_Tex2DArrayHeap by tfetch3D's stacked branch).
uint32_t HeapForTexture(const HostTexture &t) {
  if (t.stacked)
    return 3;
  switch (t.dimension) {
  case TextureDimension::Tex3D: return 1;
  case TextureDimension::Cube: return 2;
  default: return 0;
  }
}

// The bindless slot of 't' seen through 'swizzle': its own view's when that is
// the swizzle it was made with, else a view made for it (kept with 't').
uint32_t SlotForSwizzle(HostTexture &t, u32 swizzle) {
  if (swizzle == t.view_swizzle || !t.texture)
    return t.slot;
  for (const HostTexture::SwizzleView &v : t.swizzle_views) {
    if (v.swizzle == swizzle)
      return v.slot;
  }
  plume::RenderTextureViewDesc desc = t.view_desc;
  desc.componentMapping = SwizzleMapping(swizzle, t.view_swap_red_blue, t.host_format);
  HostTexture::SwizzleView v;
  v.swizzle = swizzle;
  v.view = t.texture->createTextureView(desc);
  // tw2de (2026-12-23, black menu): a failed swizzle view silently fell back to the identity
  // slot, which for an alpha-mask atlas is exactly the black-glyph sampling the view exists to
  // fix, with no log evidence. Say so (capped).
  auto note_failure = [&](const char *why) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "texture swizzle view FAILED: va %08X swizzle %03X (%s); identity slot %u sampled",
                    t.guest_va, swizzle, why, t.slot);
      TW2_PortLog(line);
    }
  };
  if (!v.view) {
    note_failure("view creation");
    return t.slot;
  }
  v.slot = Video::AllocateTextureSlotLocked();
  if (v.slot == kInvalidDescriptor) {
    note_failure("no free slot");
    Video::RetireLocked(std::move(v.view));
    return t.slot;
  }
  Video::SetTextureSlotLocked(v.slot, t.texture.get(), v.view.get(), HeapForTexture(t));
  ++g_texture_epoch;  // tw2de (2026-12-23): a new view, as WordsViewSlot
  t.swizzle_views.push_back(std::move(v));
  return t.swizzle_views.back().slot;
}

// Where a texture's guest data is depends only on the fetch constant bits in
// t.desc, so it is worked out once per texture.
void KnowGuestExtent(const TextureFetch &fetch, HostTexture &t) {
  if (!t.sample_known) {
    TextureGuestExtent(fetch, t.sample_pages, t.sample_sizes);
    t.sample_known = true;
  }
}

// tw2de (2026-12-22, black menu): full-extent guest-memory scans. The empty-upload protection used to be decided
// once, at first upload, by a sampled scan: one nonzero byte then (sparse, partial or stale content) left the
// texture unprotected forever, and a later fill by a writer that marks no store card never re-uploaded. These
// answer the actual question - does the extent hold anything - over every byte, tail included. Callers must
// have run KnowGuestExtent (or check sample_known) first.
bool ExtentAnyNonzero(HostTexture &t) {
  for (u32 i = 0; i < 2; ++i) {
    const uint32_t page = t.sample_pages[i], size = t.sample_sizes[i];
    if (!page || !size)
      continue;
    const auto *p = GuestPhysicalPtr<const uint8_t>(page << 12);
    uint32_t o = 0;
    for (; o + 8 <= size; o += 8) {
      uint64_t word = 0;
      std::memcpy(&word, p + o, sizeof(word));
      if (word != 0)
        return true;
    }
    for (; o < size; ++o)
      if (p[o] != 0)
        return true;
  }
  return false;
}

// Recompute empty_upload from what guest memory holds now. Bounded like CheckedHash's empty path: a huge
// extent keeps whatever flag it had rather than paying a full scan after every upload.
void RecomputeEmptyUpload(HostTexture &t) {
  if (!t.sample_known)
    return;
  if (uint64_t(t.sample_sizes[0]) + t.sample_sizes[1] > (8u << 20))
    return;
  t.empty_upload = !ExtentAnyNonzero(t);
}

// Non-zero 8-byte words / total words over the whole extent (a partial tail counts as one word), for the
// periodic texture-facts line. Pure reads: never CheckedHash/ExtentClean, which clear store cards.
void ExtentNonzeroWords(HostTexture &t, uint64_t &nonzero, uint64_t &total) {
  nonzero = 0;
  total = 0;
  if (!t.sample_known)
    return;
  for (u32 i = 0; i < 2; ++i) {
    const uint32_t page = t.sample_pages[i], size = t.sample_sizes[i];
    if (!page || !size)
      continue;
    const auto *p = GuestPhysicalPtr<const uint8_t>(page << 12);
    uint32_t o = 0;
    for (; o + 8 <= size; o += 8) {
      uint64_t word = 0;
      std::memcpy(&word, p + o, sizeof(word));
      ++total;
      nonzero += word != 0;
    }
    if (o < size) {
      ++total;
      bool any = false;
      for (; o < size; ++o)
        any |= p[o] != 0;
      nonzero += any;
    }
  }
}

// The ends SampleHash reads of a region, and the spans between them.
constexpr uint32_t kSampleEndBytes = 256;
constexpr uint32_t kSampleProbes = 8;
constexpr uint32_t kSampleProbeBytes = 64;

// Cheap content fingerprint of a tiled texture: the first and last 256 bytes
// of the base level and of the mip chain, and spans spread through each. The
// game streams textures into memory another one used, with the same header
// (format, size, address): masks that are white at the edges (the hill's
// blend mask after the clearing's ring stencil) have the same ends, so the
// ends alone kept the old texture. Every bound texture is checked each frame
// and its guest memory is mostly out of the cache, so the cost is the lines
// read: eight spans, gathered and hashed at once. (32 spans hashed one at a
// time were a tenth of the render thread.)
uint64_t SampleHash(const TextureFetch &fetch, HostTexture &t) {
  rtw::Scope hash_scope(rtw::kHash);  // naming build: hash_ms in [move-root]
  KnowGuestExtent(fetch, t);
  alignas(64) uint8_t gathered[2 * (2 * kSampleEndBytes + kSampleProbes * kSampleProbeBytes)];
  uint32_t at = 0;
  for (u32 i = 0; i < 2; ++i) {
    const uint32_t page = t.sample_pages[i], size = t.sample_sizes[i];
    if (!page || !size)
      continue;
    const auto *data = GuestPhysicalPtr<const uint8_t>(page << 12);
    const uint32_t n = std::min<uint32_t>(size, kSampleEndBytes);
    std::memcpy(gathered + at, data, n);
    std::memcpy(gathered + at + n, data + size - n, n);
    at += 2 * n;
    if (size > 2 * n + kSampleProbeBytes) {
      const uint32_t span = size - 2 * n - kSampleProbeBytes;
      for (uint32_t p = 1; p <= kSampleProbes; ++p) {
        const uint32_t offset = n + uint32_t(uint64_t(span) * p / (kSampleProbes + 1));
        std::memcpy(gathered + at, data + offset, kSampleProbeBytes);
        at += kSampleProbeBytes;
      }
    }
  }
  return at ? tw2de::renut_gpu::ContentHash64(gathered, at) : 0;  // tw2de: tw2de_renut_pmull_hash
}

// Fingerprint of every guest byte of a texture, for the CPU-written linear
// ones, whose writes land anywhere: N&B's font cache (FontCache.cpp,
// sub_82B8F848) inflates each new glyph into its cell of a 1920x1920 texture
// between D3DLineTexture_LockRect and D3DArrayTexture_UnlockRect.
uint64_t ContentHash(const TextureFetch &fetch, HostTexture &t) {
  rtw::Scope hash_scope(rtw::kHash);  // naming build: hash_ms in [move-root]
  KnowGuestExtent(fetch, t);
  uint64_t hash = 0;
  for (u32 i = 0; i < 2; ++i) {
    const uint32_t page = t.sample_pages[i], size = t.sample_sizes[i];
    if (page && size)
      hash = tw2de::renut_gpu::ContentHash64(GuestPhysicalPtr<const uint8_t>(page << 12), size, hash);  // tw2de
  }
  return hash;
}

// tw2de (2026-10-19, render-thread proposal 1, tw2de_renut_store_cards): whether no page of the texture's guest
// extent (both ranges; their cards are read and cleared) was written since interval 'proven'.
bool ExtentClean(HostTexture &t, uint64_t proven) {
  bool clean = proven != UINT64_MAX;
  for (u32 i = 0; i < 2; ++i) {
    if (t.sample_pages[i] && t.sample_sizes[i])
      clean &= GuestRangeCardsClean(GuestPhysicalPtr<const u8>(t.sample_pages[i] << 12), t.sample_sizes[i], proven);
  }
  return clean;
}

// The content check's hash (SampleHash of a tiled texture, ContentHash of a linear one), or the last one taken when
// the cards prove the bytes unchanged since: then the bytes are those hashed, and so would the hash be.
uint64_t CheckedHashInner(const TextureFetch &fetch, HostTexture &t, bool sampled) {
  KnowGuestExtent(fetch, t);
  // tw2de (2026-12-22, the black menu): a texture whose copy was made while its guest extent held nothing is hashed
  // in full, every frame, until the hash says it holds something. The store cards below are the port's own record of
  // guest writes, and they are exactly what let the movie's frame stay the empty picture it was uploaded as (the
  // comment on 'always_hash'); a UI atlas filled by a writer that marks no card keeps its empty copy the same way,
  // and draws as nothing under alpha blending. Only textures uploaded empty take this path, and each leaves it at the
  // first hash that differs from the one its empty copy was uploaded with, so the cost is bounded by their count.
  // Build 628: proven-empty fmt18 diffuse textures (3 known, empty every
  // frame) paid a full-extent scan every check forever. Rate-limit their
  // rescan to every 16 frames: a late fill still lands <=16 frames late
  // (never an indefinite cache -- the black-menu lesson), ~94% of the
  // scan cost gone. Escape tw2-no-empty-hash-cache.txt.
  static const bool no_empty_hash_cache = TW2_FlagFilePresent("tw2-no-empty-hash-cache.txt");
  if (t.empty_upload && u32(fetch.Format()) == 18 && !no_empty_hash_cache) {
    static std::unordered_map<u32, uint64_t> empty_scan_frame;
    const uint64_t last = empty_scan_frame.count(t.guest_va) ? empty_scan_frame[t.guest_va] : 0;
    if (last && g_frame - last < 16) {
      t.hash_interval = UINT64_MAX;
      t.last_hash = t.content_hash;
      return t.content_hash;
    }
    if (empty_scan_frame.size() < 256)
      empty_scan_frame[t.guest_va] = g_frame;
    static std::atomic<unsigned> empty_cache_said{0};
    if (empty_cache_said.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[160];
      std::snprintf(line, sizeof(line),
                    "[empty-hash-cache] fmt18 va %08X %ux%u rescan rate-limited to 16 frames",
                    t.guest_va, t.width, t.height);
      TW2_PortLog(line);
    }
  }
  if (t.empty_upload && t.sample_sizes[0] + t.sample_sizes[1] <= (8u << 20)) {
    // tw2de (2026-12-22, second pass): ask the memory whether it holds anything, do not compare hashes. content_hash
    // here is the SAMPLED hash the upload took, and a full ContentHash is never equal to it, so the comparison below
    // cleared this flag on the second frame whatever the memory held - and handed the texture back to the store cards,
    // which is how an atlas filled by a writer that marks no card stayed empty for a whole run. Eight bytes at a time
    // over the extent, capped at 8 MB, is cheap and it answers the actual question.
    const bool any = ExtentAnyNonzero(t);
    t.hash_interval = UINT64_MAX;
    if (any) {
      // Not cleared here: the flag is recomputed after the upload this forces (RecomputeEmptyUpload), so a
      // diverted or failed upload keeps its protection instead of losing it before anything was uploaded.
      return t.content_hash ^ 1ull;  // differs from what was uploaded, so this frame uploads it
    }
    t.last_hash = t.content_hash;
    return t.content_hash;  // still nothing: not uploaded again, and the cards stay out of it
  }
  // tw2de (2026-12-22, black menu): a small texture is hashed in full, every check, cards or no cards. The
  // atlases are 16-64 KiB; hashing them whole is bounded and closes every store-card hole at once - sparse
  // first upload, a fill by a writer that marks no card, a fill outside SampleHash's spans. A sampled hash
  // stored by an earlier upload differs from the full hash, so each small texture re-uploads once after this.
  if (t.sample_sizes[0] + t.sample_sizes[1] != 0 &&
      t.sample_sizes[0] + t.sample_sizes[1] <= (256u << 10)) {
    // Mandate 1231d movement: the 636 hash budget covered >256 KiB only;
    // small textures still full-hash every check (663 hash bucket 3.2 ms
    // of the 39 ms heavy record, split never logged). Same shape, scoped
    // to textures already uploaded non-empty (empty_upload returned
    // above; the movie is excluded): SampleHash every check, a changed
    // sample takes the full hash exactly as before, an unchanged sample
    // returns the uploaded content_hash with a rotating bounded full
    // rehash (<=4 textures / <=512 KiB a frame, fresh uploads jump the
    // queue like 653) healing a probe-invisible fill within one
    // rotation. First check / not yet uploaded: full hash, as before.
    // Escape tw2-small-full-hash.txt restores full-hash every check.
    static const bool small_full_hash = TW2_FlagFilePresent("tw2-small-full-hash.txt");
    // work1000 opt-in (default OFF, picture-identical when absent):
    // tw2-rehash-slow.txt halves both rotating full-rehash budgets
    // (small here, large cards-off below); fresh uploads keep queue
    // priority, so a torn fill still heals first and only the steady
    // rotation slows (healing latency doubles). Prices the designed-in
    // rehash tax (work993) in one A/B without removing it.
    static const bool rehash_slow = TW2_FlagFilePresent("tw2-rehash-slow.txt");
    const uint64_t small_bytes = uint64_t(t.sample_sizes[0]) + t.sample_sizes[1];
    if (!small_full_hash && t.uploaded && !t.movie) {
      const uint64_t sample = SampleHash(fetch, t);
      if (t.sample_hash && sample == t.sample_hash) {
        static uint64_t small_frame = ~0ull;
        static uint32_t small_seen = 0, small_total = 0, small_window = 0, small_count = 0;
        static uint64_t small_rehash_bytes = 0, small_skipped = 0, small_saved_bytes = 0;
        if (small_frame != g_frame) {
          if (small_frame != ~0ull) {
            small_total = small_seen;
            const uint32_t advance = small_count ? small_count : 1;
            small_window = small_total ? (small_window + advance) % small_total : 0;
          }
          small_frame = g_frame;
          small_seen = 0;
          small_count = 0;
          small_rehash_bytes = 0;
        }
        const uint32_t index = small_seen++;
        const uint32_t offset = index >= small_window
                                    ? index - small_window
                                    : index + (small_total ? small_total : 4) - small_window;
        static const bool no_fresh_small = TW2_FlagFilePresent("tw2-no-fresh-rehash.txt");
        const bool fresh = !no_fresh_small && t.verified_frame != 0 &&
                           g_frame > t.verified_frame && g_frame - t.verified_frame <= 16;
        const uint32_t small_budget_count = rehash_slow ? 2u : 4u;
        const uint64_t small_budget_bytes = rehash_slow ? (256u << 10) : (512u << 10);
        if ((fresh || offset < small_budget_count) && small_count < small_budget_count &&
            small_rehash_bytes + small_bytes <= small_budget_bytes) {
          ++small_count;
          small_rehash_bytes += small_bytes;
          const uint64_t hash = ContentHash(fetch, t);
          t.last_hash = hash;
          t.hash_interval = UINT64_MAX;
          if (hash != t.content_hash) {
            static std::atomic<unsigned> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 32) {
              char line[200];
              std::snprintf(line, sizeof(line),
                            "[small-hash] texture %08X %ux%u changed unseen by sample "
                            "(%llu bytes, fresh %d): re-uploading (escape "
                            "tw2-small-full-hash.txt)",
                            t.guest_va, t.width, t.height,
                            (unsigned long long)small_bytes, int(fresh));
              TW2_PortLog(line);
            }
          }
          return hash;
        }
        ++small_skipped;
        small_saved_bytes += small_bytes;
        if (small_skipped == 1 || small_skipped % 20000 == 0) {
          char line[224];
          std::snprintf(line, sizeof(line),
                        "[small-hash] sampled small-texture check on: %llu full hashes "
                        "skipped, %llu KiB not hashed (escape tw2-small-full-hash.txt)",
                        (unsigned long long)small_skipped,
                        (unsigned long long)(small_saved_bytes >> 10));
          TW2_PortLog(line);
        }
        t.last_hash = t.content_hash;
        t.hash_interval = UINT64_MAX;
        return t.content_hash;
      }
      const uint64_t hash = ContentHash(fetch, t);
      t.sample_hash = sample;
      t.last_hash = hash;
      t.hash_interval = UINT64_MAX;
      return hash;
    }
    static uint32_t logged = 0;
    if (logged++ == 0)
      TW2_PortLog("texture small full-hash: textures of 256 KiB or less bypass the store cards and hash in full");
    const uint64_t hash = ContentHash(fetch, t);
    t.last_hash = hash;
    t.hash_interval = UINT64_MAX;
    return hash;
  }
  const bool cards = tw2de::renut_gpu::StoreCardsOn();
  // tw2de (2026-12-20, the black screen): the movie's frame texture is written by the guest's own decoder, and the
  // store cards the fast path trusts do not always mark those writes. It then kept the copy it made when the planes
  // were empty, for the whole run, and every draw sampled that copy. This one texture is always hashed: one texture a
  // frame, sampled at its ends and spans, and nothing else changes.
  // tw2de (2026-12-21): the movie is identified by the data it reads, not only by the one header that was first seen
  // empty - two texture objects (43505500 and 43505540 in the 17:15 run) sample the same 0D24C000 surface, and the one
  // the quad binds was the other one.
  const bool always_hash = t.movie || (t.guest_va != 0 && t.guest_va == tw2de::renut_gpu::EmptyMovieTexture());
  // Build 621: bounded full-hash DEFAULT ON. A sampled texture over 256 KiB
  // (up to 64 MiB) is hashed in full whenever this check actually hashes --
  // the cards-clean path below still returns last_hash with zero hashing, so
  // menus/steady state are identity; a dirty or first check hashes every
  // byte, so a torn/partial streaming fill that misses SampleHash's probes
  // is detected instead of sealing stale blocks in permanently (617 audit).
  // The movie stays sampled (always_hash: one texture checked every frame).
  // Same-APK escape: tw2-no-full-hash.txt (restart to toggle). The bind-site
  // tw2-full-hash.txt every-frame falsifier is unchanged.
  static const bool no_full_hash = TW2_FlagFilePresent("tw2-no-full-hash.txt");
  const uint64_t extent_bytes = uint64_t(t.sample_sizes[0]) + t.sample_sizes[1];
  const bool bounded_full = sampled && !always_hash && !no_full_hash &&
                            extent_bytes > (256u << 10) && extent_bytes <= (64u << 20);
  if (!always_hash && cards && ExtentClean(t, t.hash_interval)) {
    t.hash_interval = CardsInterval();
    // The bytes the hash would have read: all of a linear texture; SampleHash's ends and spans of a tiled one.
    uint64_t bytes = 0;
    for (u32 i = 0; i < 2; ++i) {
      const uint32_t size = t.sample_pages[i] ? t.sample_sizes[i] : 0;
      if (!sampled) {
        bytes += size;
      } else if (size) {
        const uint32_t n = std::min<uint32_t>(size, kSampleEndBytes);
        bytes += 2 * n + (size > 2 * n + kSampleProbeBytes ? kSampleProbes * kSampleProbeBytes : 0);
      }
    }
    // tw2de (build 626, F4): bounded rotating rehash. The cards-clean path
    // returns last_hash with zero hashing, so a writer that marks no card
    // (DMA/streaming fill racing the bind check) seals torn macro-blocks
    // in permanently -- pixel noise/checker that never heals. 621's
    // bounded full-hash only runs when cards are dirty. Here the clean
    // path rehashes in full a rotating window of at most 2 eligible
    // textures per frame (4 MiB of hashing, or one texture of up to
    // 16 MiB alone; larger extents are never rehashed, the hash hitch
    // would exceed the fix). Eligible is exactly bounded_full, so
    // last_hash is a full ContentHash comparable to the rehash and the
    // tw2-no-full-hash.txt escape disables this too (a sampled last_hash
    // would mismatch every cycle and re-upload forever). The window
    // advances by the number actually hashed over last frame's eligible
    // count, so with a stable bind order every eligible texture is
    // reached in turn instead of the same first two every frame; a
    // changing eligible set makes the rotation approximate, never
    // unbounded. A mismatch returns the new hash, so the caller
    // re-uploads -- that hitch is the fix landing. Steady-state menus:
    // their textures are small/atlas class and never reach here.
    // Escape: tw2-no-rehash.txt (restart to toggle). Log: [rehash] once
    // on first engagement, then capped on mismatch.
    static const bool no_rehash = TW2_FlagFilePresent("tw2-no-rehash.txt");
    if (!no_rehash && bounded_full) {
      static uint64_t rehash_frame = ~0ull;
      static uint32_t rehash_seen = 0;    // eligible asked this frame
      static uint32_t rehash_total = 0;   // eligible asked last frame
      static uint32_t rehash_window = 0;  // first eligible index this frame
      static uint32_t rehash_count = 0;   // hashed this frame
      static uint64_t rehash_bytes = 0;
      if (rehash_frame != g_frame) {
        if (rehash_frame != ~0ull) {
          rehash_total = rehash_seen;
          const uint32_t advance = rehash_count ? rehash_count : 1;
          rehash_window = rehash_total ? (rehash_window + advance) % rehash_total : 0;
        }
        rehash_frame = g_frame;
        rehash_seen = 0;
        rehash_count = 0;
        rehash_bytes = 0;
      }
      const uint32_t index = rehash_seen++;
      const uint32_t offset = index >= rehash_window
                                  ? index - rehash_window
                                  : index + (rehash_total ? rehash_total : 2) - rehash_window;
      if (offset < 2 && rehash_count < 2 &&
          (rehash_bytes + extent_bytes <= (4u << 20) ||
           (rehash_count == 0 && extent_bytes <= (16u << 20)))) {
        ++rehash_count;
        rehash_bytes += extent_bytes;
        static std::atomic<unsigned> engaged{0};
        if (engaged.fetch_add(1, std::memory_order_relaxed) == 0)
          TW2_PortLog("[rehash] bounded rotating rehash on (escape tw2-no-rehash.txt)");
        const uint64_t hash = ContentHash(fetch, t);
        if (hash != t.last_hash) {
          if (t.uploaded) {
            static std::atomic<unsigned> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 32) {
              char line[220];
              std::snprintf(line, sizeof(line),
                            "[rehash] texture %08X changed under clean cards (%llu bytes): re-uploading "
                            "(escape tw2-no-rehash.txt)",
                            t.guest_va, static_cast<unsigned long long>(extent_bytes));
              TW2_PortLog(line);
            }
          }
          t.last_hash = hash;
          return hash;
        }
      }
    }
    if (tw2de::renut_gpu::StoreCardsVerifyOn()) {
      const uint64_t hash = (sampled && !bounded_full) ? SampleHash(fetch, t) : ContentHash(fetch, t);
      if (hash != t.last_hash) {
        static uint32_t logged = 0;
        if (logged++ < 32)
          RGPU_WARN("[cards] texture {:08X} (physical {:08X}, {} bytes) changed under clean cards: a writer of guest "
                    "memory that marks none (tw2de_renut_store_cards_verify)",
                    t.guest_va, t.sample_pages[0] << 12, bytes);
        tw2de::renut_gpu::CountTextureCards(bytes, 3);
        t.last_hash = hash;
        return hash;
      }
    }
    tw2de::renut_gpu::CountTextureCards(bytes, 0);
    return t.last_hash;
  }
  // Build 636 (lane C, freeze/judder/skull-window stalls): the 621
  // bounded full-hash assumed the cards-clean path above returns
  // last_hash with zero hashing in steady state. The store-cards latch
  // is OFF in the shipped binary (g_tw2de_store_cards=0; generated
  // guest code marks no cards), so that path never runs and this line
  // hashed the ENTIRE extent of every sampled texture over 256 KiB,
  // once per frame, forever -- unbounded aggregate render-thread work
  // that grows exactly while streaming brings new large textures in
  // (the loading-skull window), unevening frame time and guest dt.
  // Fix, cards-off only (cards-on identity): SampleHash (~2 KiB of
  // probes) every check; a changed sample (or first check) takes the
  // full hash and the upload decision exactly as today; an unchanged
  // sample returns the uploaded content_hash, with a rotating bounded
  // full rehash (<=2 textures / <=4 MiB a frame, one <=16 MiB alone --
  // the F4 budget, which was likewise dead inside the cards-clean
  // branch) healing a torn fill the probes missed, by re-upload.
  // Correctness is strictly between pre-621 sampled-only and today:
  // probe-visible changes land the same frame, probe-invisible ones
  // within one rotation. Escape tw2-hash-every-frame.txt restores the
  // 634 behaviour exactly; tw2-no-full-hash.txt still means
  // sampled-only. Log: [hash-budget] first engagement + capped
  // rehash-mismatch lines.
  static const bool hash_every_frame = TW2_FlagFilePresent("tw2-hash-every-frame.txt");
  if (bounded_full && !cards && !hash_every_frame) {
    const uint64_t sample = SampleHash(fetch, t);
    if (!t.uploaded || !t.sample_hash || sample != t.sample_hash) {
      const uint64_t hash = ContentHash(fetch, t);
      t.sample_hash = sample;
      t.last_hash = hash;
      t.hash_interval = UINT64_MAX;
      return hash;
    }
    static uint64_t budget_frame = ~0ull;
    static uint32_t budget_seen = 0, budget_total = 0, budget_window = 0, budget_count = 0;
    static uint64_t budget_bytes = 0;
    if (budget_frame != g_frame) {
      if (budget_frame != ~0ull) {
        budget_total = budget_seen;
        const uint32_t advance = budget_count ? budget_count : 1;
        budget_window = budget_total ? (budget_window + advance) % budget_total : 0;
      }
      budget_frame = g_frame;
      budget_seen = 0;
      budget_count = 0;
      budget_bytes = 0;
    }
    const uint32_t index = budget_seen++;
    const uint32_t offset = index >= budget_window
                                ? index - budget_window
                                : index + (budget_total ? budget_total : 2) - budget_window;
    // Build 653 (stale 32x32 blocks): uniform rotation reaches a
    // torn streaming fill only after ~eligible/2 frames, so checker
    // blocks sealed at first upload persist for seconds. A texture
    // uploaded within the last 16 frames (verified_frame is set on
    // the tiled upload path below; linear textures never reach
    // here) jumps the rotation queue -- same per-frame budget
    // (<=2, <=8 MiB shape below), steady textures rotate as before
    // once streaming settles. Escape tw2-no-fresh-rehash.txt.
    static const bool no_fresh_rehash = TW2_FlagFilePresent("tw2-no-fresh-rehash.txt");
    static const bool rehash_slow = TW2_FlagFilePresent("tw2-rehash-slow.txt");  // work1000, see small path
    const bool fresh_upload = !no_fresh_rehash && t.verified_frame != 0 &&
                              g_frame > t.verified_frame &&
                              g_frame - t.verified_frame <= 16;
    const uint32_t budget_count_max = rehash_slow ? 1u : 2u;
    const uint64_t budget_bytes_max = rehash_slow ? (2u << 20) : (4u << 20);
    if ((fresh_upload || offset < budget_count_max) && budget_count < budget_count_max &&
        (budget_bytes + extent_bytes <= budget_bytes_max ||
         (budget_count == 0 && extent_bytes <= (16u << 20)))) {
      ++budget_count;
      budget_bytes += extent_bytes;
      static std::atomic<unsigned> engaged{0};
      if (engaged.fetch_add(1, std::memory_order_relaxed) == 0)
        TW2_PortLog(rehash_slow ? "[hash-budget] cards-off sampled check + rotating full rehash on, "
                                  "SLOW budgets (tw2-rehash-slow.txt; escape tw2-hash-every-frame.txt)"
                                : "[hash-budget] cards-off sampled check + rotating full rehash on "
                                  "(escape tw2-hash-every-frame.txt)");
      const uint64_t hash = ContentHash(fetch, t);
      if (hash != t.content_hash) {
        static std::atomic<unsigned> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 32) {
          char line[200];
          std::snprintf(line, sizeof(line),
                        "[hash-budget] texture %08X fmt %u %ux%u changed unseen by sample "
                        "(%llu bytes, fresh %d upload_age %llu): re-uploading",
                        t.guest_va, u32(t.guest_format), t.width, t.height,
                        static_cast<unsigned long long>(extent_bytes), int(fresh_upload),
                        (unsigned long long)(t.verified_frame && g_frame >= t.verified_frame
                                                 ? g_frame - t.verified_frame
                                                 : 0));
          TW2_PortLog(line);
        }
        t.sample_hash = sample;
        t.last_hash = hash;
        t.hash_interval = UINT64_MAX;
        return hash;
      }
    }
    t.last_hash = t.content_hash;
    t.hash_interval = UINT64_MAX;
    return t.content_hash;
  }
  const uint64_t hash = (sampled && !bounded_full) ? SampleHash(fetch, t) : ContentHash(fetch, t);
  t.last_hash = hash;
  t.hash_interval = cards ? CardsInterval() : UINT64_MAX;
  if (cards)
    tw2de::renut_gpu::CountTextureCards(0, 1);
  return hash;
}

// work1010d: shadow census wrapper. The inner hash still decides; the
// census arms the extent's pages before it and compares verdicts after.
// Empty-upload and movie textures return synthetic hashes (content_hash,
// content_hash ^ 1) that say nothing about bytes changing, so they are
// excluded rather than counted as misses or false dirt. The mode key
// separates the sampled and full hash domains where the extent size
// makes that decidable here; a domain switch inside one mode can still
// read as a changed hash, so texture misses corroborate the exact-domain
// stream misses instead of standing alone.
uint64_t CheckedHash(const TextureFetch &fetch, HostTexture &t, bool sampled) {
  KnowGuestExtent(fetch, t);
  int ww_token = -1;
  if (!t.empty_upload && !t.movie) {
    tw2ww::Range ranges[2];
    int count = 0;
    for (u32 i = 0; i < 2; ++i) {
      if (t.sample_pages[i] && t.sample_sizes[i])
        ranges[count++] = {t.sample_pages[i] << 12, t.sample_sizes[i]};
    }
    const uint32_t extent = t.sample_sizes[0] + t.sample_sizes[1];
    const uint32_t mode = (sampled ? 1u : 0u) | (extent > (256u << 10) ? 2u : 0u);
    ww_token = tw2ww::BeforeRanges(ranges, count, tw2ww::kTexture, mode);
  }
  const uint64_t hash = CheckedHashInner(fetch, t, sampled);
  tw2ww::After(ww_token, hash);
  return hash;
}

struct LevelSource {
  const uint8_t *base = nullptr;  // start of the level's storage (or its packed tail)
  uint32_t pitch_blocks = 0;      // blocks per row of the storage
  uint32_t height_blocks = 0;     // rows of blocks per depth slice (3D)
  uint32_t x_blocks = 0, y_blocks = 0, z_offset = 0;  // offset inside a packed tail
};

// Untiles/copies one subresource (level, slice) into 'dst' rows of host blocks.
// Tiled rows are copied a run of blocks at a time where the tiling keeps
// them together, as the game's UntileSurface does.
void ReadLevel(const TextureFormatInfo &info, const TextureFetch &fetch, const LevelSource &src,
               uint32_t blocks_w, uint32_t blocks_h, uint32_t depth, uint8_t *dst,
               uint32_t dst_row_pitch, uint32_t dst_slice_pitch) {
  const uint32_t gbpb = info.guest_block_bytes;
  const uint32_t hbpb = info.host_block_bytes;
  const uint32_t bpb_log2 = uint32_t(std::countr_zero(gbpb));
  const u32 endian = fetch.Endian();
  const bool is_3d = fetch.Dimension() == TextureDimension::Tex3D;
  const uint32_t run = is_3d ? 1 : TiledRunBlocks(bpb_log2);

  // tw2de (2026-11-06): blocks kept as they are are gathered straight into the staging row and swapped there (no
  // row buffer, no second copy); the others through a per-thread row buffer (no allocation per level).
  const bool direct = info.conversion == TexelConversion::Copy && hbpb == gbpb;
  thread_local std::vector<uint8_t> t_row;
  if (!direct && t_row.size() < size_t(blocks_w) * gbpb)
    t_row.resize(size_t(blocks_w) * gbpb);
  for (uint32_t z = 0; z < depth; ++z) {
    for (uint32_t y = 0; y < blocks_h; ++y) {
      const uint32_t sy = y + src.y_blocks;
      const uint32_t sz = z + src.z_offset;
      uint8_t *out = dst + size_t(z) * dst_slice_pitch + size_t(y) * dst_row_pitch;
      uint8_t *row = direct ? out : t_row.data();
      const size_t row_size = size_t(blocks_w) * gbpb;
      if (fetch.Tiled()) {
        for (uint32_t x = 0; x < blocks_w;) {
          const uint32_t sx = x + src.x_blocks;
          const uint32_t offset =
              is_3d ? TiledOffset3D(sx, sy, sz, src.pitch_blocks, src.height_blocks, bpb_log2)
                    : TiledOffset2D(sx, sy, src.pitch_blocks, bpb_log2);
          const uint32_t count = std::min(run - sx % run, blocks_w - x);
          std::memcpy(row + size_t(x) * gbpb, src.base + offset, size_t(count) * gbpb);
          x += count;
        }
      } else {
        const size_t offset = (size_t(sz) * src.height_blocks + sy) * src.pitch_blocks * gbpb +
                              size_t(src.x_blocks) * gbpb;
        std::memcpy(row, src.base + offset, row_size);
      }
      SwapEndian(endian, row, row, row_size);
      if (direct)
        continue;
      if (info.conversion == TexelConversion::Copy)
        std::memcpy(out, row, size_t(blocks_w) * hbpb);
      else if (info.decoded_blocks)
        DecodeBlockRow(info.conversion, row, out, blocks_w, dst_row_pitch / info.block_size);
      else
        ConvertTexels(info.conversion, row, out, blocks_w);
    }
  }
}

// tw2de (2026-10-28): a large level untiled by the render thread and two helpers (cores 0 and 2, the render thread's
// priority), a third of its rows each. The 2026-10-28 load_detail run: an area load's uploads were 124-311 ms a frame,
// nearly all of it ReadLevel (a 4096x4096 DXT1 level 38 ms, 2048x2048 ones 12-17 ms), while the game waited.
class UntileHelpers {
public:
  static constexpr u32 kParts = 3;  // the render thread is part 0

  // tw2de (2026-11-05, seen16): fn takes its work from a counter of its own (any part may run any piece, or none):
  // the render thread's fn(0) does whatever the helpers did not take, and only the helpers that joined are waited for.
  void Run(const std::function<void(u32)> &fn) {
    Start();
    {
      std::lock_guard lock(mutex_);
      fn_ = &fn;
      busy_ = 0;
      active_ = true;
      ++generation_;
    }
    wake_.notify_all();
    fn(0);
    std::unique_lock lock(mutex_);
    active_ = false;
    done_.wait(lock, [this] { return busy_ == 0; });
    fn_ = nullptr;
  }

  void Loop(u32 index) {
    tw2de::renut_gpu::OnCopyHelperStart(index);
    uint64_t seen = 0;
    for (;;) {
      const std::function<void(u32)> *fn;
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return generation_ != seen; });
        seen = generation_;
        if (!active_)
          continue;  // that run is over
        fn = fn_;
        ++busy_;
      }
      (*fn)(index + 1);
      {
        std::lock_guard lock(mutex_);
        --busy_;
      }
      done_.notify_one();
    }
  }

private:
  void Start();
  bool started_ = false;
  std::mutex mutex_;
  std::condition_variable wake_, done_;
  uint64_t generation_ = 0;
  u32 busy_ = 0;         // helpers inside the current run's fn
  bool active_ = false;  // a run is taking helpers
  const std::function<void(u32)> *fn_ = nullptr;
};
UntileHelpers g_untile_helpers;

void UntileHelpers::Start() {
  if (started_)
    return;
  started_ = true;
  tw2de::renut_gpu::StartLongLivedThread([] { g_untile_helpers.Loop(0); }, 64 << 10);
  tw2de::renut_gpu::StartLongLivedThread([] { g_untile_helpers.Loop(1); }, 64 << 10);
}

}  // namespace

// tw2de (2026-11-05, seen15): the helpers for other render-thread copies too (draw.cpp FlushVertexFillsLocked).
void RunOnCopyHelpers(const std::function<void(u32)> &fn) { g_untile_helpers.Run(fn); }

void ParallelMemcpy(void *dst, const void *src, size_t bytes) {
  if (bytes < kParallelMemcpyBytes) {
    std::memcpy(dst, src, bytes);
    return;
  }
  // Pieces of a twelfth (at least 64 KB) on 64-byte boundaries, taken in turn (UntileHelpers::Run).
  const size_t piece = std::max<size_t>(64u << 10, (bytes / 12 + 63u) & ~size_t(63));
  std::atomic<size_t> next{0};
  const std::function<void(u32)> part = [&](u32) {
    for (size_t begin; (begin = next.fetch_add(piece, std::memory_order_relaxed)) < bytes;)
      std::memcpy(static_cast<u8 *>(dst) + begin, static_cast<const u8 *>(src) + begin, std::min(piece, bytes - begin));
  };
  g_untile_helpers.Run(part);
}

namespace {

// ReadLevel, split by rows over the helpers when the level is large (256 KB of guest blocks or more, one slice).
// A level ReadLevelParallel splits in bands (else read in one piece).
bool LevelIsLarge(const TextureFormatInfo &info, uint32_t blocks_w, uint32_t blocks_h, uint32_t depth) {
  return depth == 1 && blocks_h >= 3 * 16 && uint64_t(blocks_w) * blocks_h * info.guest_block_bytes >= (256u << 10);
}
// tw2de (2026-11-06): a texture's small levels together under this: read on the render thread alone.
constexpr uint64_t kSmallReadsParallelBytes = 16u << 10;
uint32_t g_small_read_levels = 0;  // levels read as small ones (the [burst] line's count)

void ReadLevelParallel(const TextureFormatInfo &info, const TextureFetch &fetch, const LevelSource &src,
                       uint32_t blocks_w, uint32_t blocks_h, uint32_t depth, uint8_t *dst, uint32_t dst_row_pitch,
                       uint32_t dst_slice_pitch) {
  if (!LevelIsLarge(info, blocks_w, blocks_h, depth)) {
    ReadLevel(info, fetch, src, blocks_w, blocks_h, depth, dst, dst_row_pitch, dst_slice_pitch);
    return;
  }
  // tw2de (2026-11-05, seen16): 12 bands taken in turn (UntileHelpers::Run: a helper may join late or not at all).
  constexpr u32 kBands = 4 * UntileHelpers::kParts;
  std::atomic<u32> next{0};
  const std::function<void(u32)> part = [&](u32) {
    for (u32 k; (k = next.fetch_add(1, std::memory_order_relaxed)) < kBands;) {
      const uint32_t y0 = blocks_h * k / kBands, y1 = blocks_h * (k + 1) / kBands;
      if (y1 <= y0)
        continue;
      LevelSource band = src;
      band.y_blocks += y0;
      ReadLevel(info, fetch, band, blocks_w, y1 - y0, 1, dst + size_t(y0) * dst_row_pitch, dst_row_pitch,
                dst_slice_pitch);
    }
  };
  g_untile_helpers.Run(part);
}

// Staging data read from guest memory at submission rather than at the draw,
// the way the GPU reads a texture when it executes (see BindTextureLocked).
struct PendingFill {
  TextureFormatInfo info;
  TextureFetch fetch;
  LevelSource src;
  uint32_t blocks_w, blocks_h, depth;
  uint8_t *dst;
  uint32_t row_pitch, slice_pitch;
  // tw2de (2026-12-24, atlas probe): a deferred BC3 base level is probed
  // in FlushTextureFillsLocked, when its guest bytes are actually read,
  // not at record time (the defer_read timing skew). 0 = no probe.
  uint32_t probe_va = 0;
  uint32_t probe_host_format = 0;
};
std::vector<PendingFill> g_pending_fills;

// tw2de (2026-10-27): the levels of a texture made from memexport windows on the GPU (draw.h ExportUntile):
// The game's texture kernels write DXT textures (formats 18 and 20, tiled 2D, 256-512 KB) into 32 MB memexport windows,
// and every draw sampling one waited for the GPU and then for the CPU to take the windows back to guest memory
// (30-140 ms each, about ten an area load). A level with pending exports is untiled from the newest window holding
// it, one without from guest memory as before. Only whole blocks the host keeps as they are (no conversion), tiled,
// 2D, one slice; any texture else (or a level two windows share) is not made this way, and its draw waits as before.
struct ExportUntilePlan {
  u32 count = 0;
  u32 slices = 1;  // 6 for a cube map (its faces, slice_bytes apart)
  bool gpu[16] = {};
  ExportUntile levels[16];
  u32 slice_bytes[16] = {};
  bool complete = true;  // tw2de (2026-11-05): no level with pending results left to a record-time read
};

bool PlanExportUntile(const TextureFetch &fetch, ExportUntilePlan &plan) {
  plan = {};
  // tw2de (2026-10-27): cube maps too (6 faces, each a 2D slice of the level): two of the game's kernel-made
  // textures are (64x64x6 DXT5, 256x256x6 DXT1).
  const bool cube = fetch.Dimension() == TextureDimension::Cube;
  // tw2de (2026-10-30): and linear 2D levels when the windows are guest memory (copied and swapped on the GPU: the
  // loading screen's 320x176 icons were a wait and a CPU upload each frame).
  const bool zero_copy = ExportsZeroCopyLocked();
  if (!IsDeko3D() || (!fetch.Tiled() && !(zero_copy && !cube)) ||
      (fetch.Dimension() != TextureDimension::Tex2D && !cube) || fetch.Stacked())
    return false;
  const TextureFormatInfo info = GetTextureFormatInfo(fetch.Format(), AllSigned(fetch));
  if (info.conversion != TexelConversion::Copy || info.decoded_blocks || info.host == plume::RenderFormat::UNKNOWN ||
      info.host_block_bytes != info.guest_block_bytes || !std::has_single_bit(info.guest_block_bytes))
    return false;
  const u32 log2b = u32(std::countr_zero(info.guest_block_bytes));
  if (log2b < 2 || log2b > 4)
    return false;
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  if (depth != (cube ? 6u : 1u))
    return false;
  plan.slices = depth;
  const u32 size_levels = 32 - u32(std::countl_zero(std::max(width, height)));
  const u32 levels = REXCVAR_GET(tw2de_diag_base_level_only) ? 1u : std::min({fetch.MaxMipLevel() + 1, size_levels, 16u});
  u32 block_width, block_height;
  FormatBlockSize(fetch.Format(), block_width, block_height);
  const u32 bs = info.block_size;
  u32 gpu_levels = 0;
  for (u32 level = 0; level < levels; ++level) {
    const TextureLevelLayout layout = GetTextureLevelLayout(fetch, level);
    if (!layout.page)
      continue;
    const u32 base = (layout.page << 12) + layout.offset;
    const u32 bytes = layout.slice_bytes * depth;  // every face of a cube map
    if (!ExportsPendingForRangeLocked(base, bytes))
      continue;  // guest memory has it
    ExportUntile &u = plan.levels[level];
    if (!ExportWindowForRangeLocked(base, bytes, u.slot, u.source_offset)) {
      // tw2de (2026-10-30, tw2de_memexport_zero_copy): not a kernel's output the GPU may read in place
      // (draw.cpp ZeroCopyReadOnGpuLocked): uploaded from guest memory as the draw is recorded, as the game's fence
      // promises; no wait (DrawNeedsExportFlush agrees). The first zero-copy build read every level of a pending window
      // on the GPU at execution time, and every tiled level of 64 KB or more from guest memory too, pending or not: the
      // bind path took "made on the GPU" for "pending" and uploaded 60-70 textures a frame, every frame
      // (tw2de_022.log), and the loading screen's icons were read after the game had moved on.
      if (zero_copy) {
        plan.complete = false;
        continue;
      }
      return false;  // pending, but no one window holds it all
    }
    u.linear = !fetch.Tiled();
    plan.slice_bytes[level] = layout.slice_bytes;
    const u32 w = std::max(1u, width >> level), h = std::max(1u, height >> level);
    u.pitch_blocks = layout.pitch_texels / block_width;
    u.x_blocks = layout.tail_x_blocks;
    u.y_blocks = layout.tail_y_blocks;
    u.blocks_w = (w + bs - 1) / bs;
    u.blocks_h = (h + bs - 1) / bs;
    u.log2_block_bytes = log2b;
    u.endian = fetch.Endian();
    u.row_pitch = (u.blocks_w * info.host_block_bytes + 255u) & ~255u;
    plan.gpu[level] = true;
    ++gpu_levels;
  }
  plan.count = levels;
  return gpu_levels != 0;
}

} // namespace

bool ExportTextureOnGpuLocked(const TextureFetch &fetch) {
  ExportUntilePlan plan;
  return PlanExportUntile(fetch, plan);
}

// tw2de (2026-10-28): the render thread's time in Upload (the [burst] line, draw.cpp).
std::atomic<uint64_t> g_texture_upload_ns{0};

uint64_t TakeTextureUploadNs() {
  return g_texture_upload_ns.exchange(0, std::memory_order_relaxed);
}

// F46 (perf beyond F43): levels untiled on the GPU from guest memory
// (Upload's gpu_untile path, now Vulkan as well as deko3d), counted
// for the harness and named in the log so a device run proves the
// path engaged instead of silently staying on the CPU untile.
std::atomic<uint64_t> g_gpu_untile_levels{0};
std::atomic<uint64_t> g_gpu_untile_bytes{0};
void NoteGpuUntileLevel(uint64_t bytes) {
  const uint64_t levels = g_gpu_untile_levels.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint64_t total = g_gpu_untile_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
  if (levels <= 4 || (levels % 1000) == 0) {
    char line[160];
    std::snprintf(line, sizeof(line), "[gpu-untile] %llu levels untiled on the GPU (%llu guest bytes)",
                  (unsigned long long)levels, (unsigned long long)total);
    TW2_PortLog(line);
  }
}
extern "C" void Tw2GpuUntileCounters(uint64_t *out) {
  if (out == nullptr)
    return;
  out[0] = g_gpu_untile_levels.load(std::memory_order_relaxed);
  out[1] = g_gpu_untile_bytes.load(std::memory_order_relaxed);
}

// tw2de (2026-10-28): the uploads since the last report, for the [burst] line (TakeTextureUploadReport): how many,
// their time, the part of it untiling on the CPU (ReadLevel) and the deferred fills (FlushTextureFillsLocked), and the
// slowest few. Render thread only.
struct UploadTop {
  double ms = 0.0, read_ms = 0.0;
  u32 va = 0, width = 0, height = 0, depth = 0, mips = 0, format = 0;
  bool deferred = false;
};
struct UploadStats {
  uint32_t count = 0, deferred = 0, fills = 0;
  double ms = 0.0, read_ms = 0.0, fill_ms = 0.0;
  UploadTop top[4];
} g_upload_stats;
double g_upload_read_ms = 0.0;  // the current Upload's ReadLevel time

// tw2de (2026-11-05, the texture bursts): why host textures are made and uploaded, per frame, and how many uploads
// carry bytes a host texture already had (the same layout and content hash: a content cache would have saved them).
// A [texburst] line for a frame whose texture work came to 5 ms or more (tw2de_diag_vsync_timing). Render thread.
namespace {
uint64_t HostTextureBytes(const HostTexture &t);  // further down
}  // namespace
enum TexWhy : uint32_t {
  kWhyNew = 0,     // a header address never seen (or seen so long ago it was forgotten)
  kWhyDesc,        // the header's description changed (another texture at that address)
  kWhyScale,       // its resolve scale changed
  kWhyIdle,        // released before as idle (EvictIdleTexturesLocked), bound again
  kWhyCold,        // released before as cold under the memory reserve (EvictColdTexturesLocked)
  kWhyMemory,      // released when its memory was freed or replaced (ReleaseHostTexturesInMemoryLocked)
  kWhyCount
};
constexpr const char *kWhyNames[kWhyCount] = {"new address", "description changed", "scale changed",
                                              "released as idle", "released as cold", "memory replaced"};
struct TexBurst {
  uint32_t made[kWhyCount] = {};
  double make_ms = 0.0;
  uint32_t uploads_new = 0, uploads_changed = 0;  // uploads of made textures; of kept ones whose content changed
  uint32_t dup_other = 0, dup_same = 0;  // uploads whose content a texture had: at another address / at this one
  uint64_t dup_bytes = 0;
  double dup_ms = 0.0;
  uint32_t restored = 0;  // tw2de (2026-11-05): parked host textures taken back in place of an upload
  uint64_t restored_bytes = 0;
  uint32_t adopted = 0;  // tw2de (2026-11-05): made from memexport windows, the results' hash taken (no upload)
  uint64_t adopted_bytes = 0;
  uint32_t gpu_levels = 0;  // tw2de (2026-11-05): levels untiled on the GPU, their guest bytes, the CPU's copy of them
  uint64_t gpu_bytes = 0;
  double gpu_copy_ms = 0.0;
  // tw2de (2026-11-06): the rest of the bind's texture time at an area entry (run 085a600a: textures 25.8 ms on the
  // render thread, uploads 14.5): the content checks before an upload decision, the composite copies.
  uint32_t checks = 0, composites = 0;
  double check_ms = 0.0, composite_ms = 0.0;
  // tw2de (2026-11-06): whole binds (BindTextureLocked, outermost calls), those that made a host texture and the rest.
  uint32_t binds_made = 0, binds_kept = 0;
  double bind_made_ms = 0.0, bind_kept_ms = 0.0;
} g_texburst;
uint32_t g_bind_depth = 0;  // BindTextureLocked's own nesting (it calls itself after taking a parked texture back)
std::unordered_map<u32, uint8_t> g_tex_released;  // header address -> TexWhy it was released for
std::unordered_map<uint64_t, u32> g_tex_contents;  // layout + content hash -> the header address uploaded with it

void NoteTextureReleased(u32 va, TexWhy why) {
  if (g_tex_released.size() >= 65536)
    g_tex_released.clear();
  g_tex_released[va] = uint8_t(why);
}

// The bytes a texture's content check hashed, with the layout they were read as (not the address).
uint64_t ContentKey(const u32 desc[6], uint64_t hash) {
  const u32 words[5] = {desc[0], desc[1] & 0xFFFu, desc[2], desc[5] & 0xFFFu, desc[3]};
  return XXH3_64bits_withSeed(words, sizeof(words), hash);
}

// tw2de (2026-11-05, the texture bursts): parked host textures. Run 8b92fd2c: in play the game re-described 30-35
// textures at their addresses (frames 3949-3950: "description changed") and then brought the content back, and the
// renderer uploaded it again: 35 uploads of 36.7 MB in 69 ms at frame 3951, 22 of 33 MB in 43 ms at 4655, all
// "content a host texture had already, at the same address". A host texture replaced at its address (another
// description there, or its content changed) now waits here a while; when that address asks for an upload whose
// layout and content hash are a parked one's, that one is taken back instead. The same content check as the cache's
// own: a texture kept at its address is not uploaded again while that hash stays the same. Only textures from guest
// memory (none a resolve or the GPU wrote). At most kParkCount / kParkBytes (the oldest go first past them), with no
// time limit; all go when the GPU memory or the bindless table runs low (the evictions).
struct ParkedTexture {
  u32 va = 0;
  uint64_t key = 0, frame = 0, bytes = 0;
  std::unique_ptr<HostTexture> t;
};
constexpr size_t kParkCount = 64;
constexpr uint64_t kParkBytes = 96ull << 20;
std::vector<ParkedTexture> g_parked;
uint64_t g_parked_bytes = 0;

namespace {
void Retire(HostTexture &t);  // further down
// Build 636 (gen-mips sidecar, defined after MakeResolveMipsLocked):
// the sidecar slot to sample for 't', or UINT32_MAX to sample 't'
// itself. Generates the chain when eligible and within budget/cap.
uint32_t GenMipsSlotLocked(HostTexture &t, const TextureFetch &device_fetch, u32 eff_swizzle,
                           BindEffects *fx, bool alpha_mask, uint32_t &levels_out);
void RetireGenMipsLocked(HostTexture &owner);
}  // namespace

bool ParkOn() {
  static const bool on = !REXCVAR_GET(tw2de_diag_no_texture_park);
  return on;
}

bool Parkable(const HostTexture &t) {
  // tw2de (2026-12-24): an owner with a dedicated movie upload child is
  // not parkable: the parked-content key knows nothing of the child, and
  // restoring it would resurrect a stale picture source.
  return ParkOn() && t.texture && t.uploaded && t.content_hash && !t.gpu_written && !t.render_target && !t.words &&
         !t.movie_upload && !t.handed_from && !t.held_current;
}

void UnparkAtLocked(size_t i, bool retire) {
  if (retire && g_parked[i].t)
    Retire(*g_parked[i].t);
  g_parked_bytes -= g_parked[i].bytes;
  g_parked.erase(g_parked.begin() + std::ptrdiff_t(i));
}

void DropParkedLocked() {
  while (!g_parked.empty())
    UnparkAtLocked(g_parked.size() - 1, true);
}

// 't' leaves its address (the slot is empty after). Requires Parkable(*t).
void ParkLocked(u32 va, std::unique_ptr<HostTexture> &slot) {
  ++g_texture_epoch;  // as Retire does: bound sets made with it are made again
  ParkedTexture p;
  p.va = va;
  p.key = ContentKey(slot->desc, slot->content_hash);
  p.frame = g_frame;
  p.bytes = HostTextureBytes(*slot);
  p.t = std::move(slot);
  g_parked_bytes += p.bytes;
  g_parked.push_back(std::move(p));
  while (!g_parked.empty() && (g_parked.size() > kParkCount || g_parked_bytes > kParkBytes))
    UnparkAtLocked(0, true);  // the oldest first
}

// The parked texture of 'va' with this layout and content, put back in 'slot' (whose texture is parked or retired).
bool TakeParkedLocked(u32 va, std::unique_ptr<HostTexture> &slot, const u32 desc[6], uint64_t hash) {
  if (g_parked.empty() || !slot)
    return false;
  const uint64_t key = ContentKey(desc, hash);
  for (size_t i = g_parked.size(); i-- > 0;) {
    ParkedTexture &p = g_parked[i];
    if (p.va != va || p.key != key || !p.t || p.t->scale != slot->scale ||
        std::memcmp(p.t->desc, desc, sizeof(p.t->desc)) != 0)
      continue;
    std::unique_ptr<HostTexture> back = std::move(p.t);
    const uint64_t bytes = p.bytes;
    UnparkAtLocked(i, false);
    HostTexture &now = *slot;
    // The content check's state is the texture's now (the cards' interval of the hash just taken).
    back->last_hash = now.last_hash;
    back->hash_interval = now.hash_interval;
    back->content_hash = hash;
    back->sample_hash = now.sample_hash;  // build 636: same content, same sample baseline
    back->uploaded = true;
    RecomputeEmptyUpload(*back);  // tw2de: its empty state is what guest memory holds now, not when it was parked
    back->checked_frame = g_frame;
    back->used_frame = g_frame;
    back->composite_copied = ~0ull;
    if (Parkable(now)) {
      ParkLocked(va, slot);
    } else {
      Retire(now);
      slot.reset();
    }
    slot = std::move(back);
    ++g_texture_epoch;
    ++g_texburst.restored;
    g_texburst.restored_bytes += bytes;
    return true;
  }
  return false;
}

void TexBurstReportLocked(uint64_t frame) {
  TexBurst b = g_texburst;
  g_texburst = {};
  // The frame's upload time: draw.cpp's [burst] stats take the sum (TakeTextureUploadNs) right after this, each frame.
  const double frame_upload_ms = double(g_texture_upload_ns.load(std::memory_order_relaxed)) / 1e6;
  if (!tw2de::frame_timing::On() ||
      (b.make_ms + frame_upload_ms < 5.0 && b.restored_bytes + b.adopted_bytes < (4u << 20)))
    return;
  static uint32_t logged = 0;
  if (logged++ >= 200)
    return;
  std::string made;
  uint32_t made_all = 0;
  for (uint32_t i = 0; i < kWhyCount; ++i) {
    made_all += b.made[i];
    if (b.made[i])
      made += fmt::format("{}{} {}", made.empty() ? "" : ", ", kWhyNames[i], b.made[i]);
  }
  RGPU_INFO("[texburst] frame {}: host textures made {} in {:.1f} ms ({}); uploads {:.1f} ms: {} of made textures, {} "
            "of kept ones changed; uploads whose content a host texture had already: {} from another address, {} at "
            "the same address ({:.1f} MB, {:.1f} ms); kept host textures taken back instead of an upload: {} ({:.1f} MB); "
            "levels untiled on the GPU {} ({:.1f} MB, copied for it in {:.1f} ms); made from memexport windows and kept "
            "when the results came (no upload) {} ({:.1f} MB); content checks {} in {:.1f} ms, composite copies {} in "
            "{:.1f} ms; binds that made a texture {} in {:.1f} ms (uploads included), the other binds {} in {:.1f} ms",
            frame, made_all, b.make_ms, made.empty() ? "-" : made, frame_upload_ms, b.uploads_new, b.uploads_changed,
            b.dup_other, b.dup_same, double(b.dup_bytes) / (1 << 20), b.dup_ms, b.restored,
            double(b.restored_bytes) / (1 << 20), b.gpu_levels, double(b.gpu_bytes) / (1 << 20), b.gpu_copy_ms,
            b.adopted, double(b.adopted_bytes) / (1 << 20), b.checks, b.check_ms, b.composites, b.composite_ms,
            b.binds_made, b.bind_made_ms, b.binds_kept, b.bind_kept_ms);
}

std::string TakeTextureUploadReport() {
  UploadStats st = g_upload_stats;
  g_upload_stats = {};
  if (!st.count && !st.fills)
    return {};
  const uint32_t small = g_small_read_levels;
  g_small_read_levels = 0;
  std::string out = fmt::format("{} uploads ({} with their reads deferred) {:.1f} ms, of it untiling on the CPU {:.1f} "
                                "ms ({} small levels, a texture's together over the copy helpers); {} deferred reads "
                                "{:.1f} ms; slowest:",
                                st.count, st.deferred, st.ms, st.read_ms, small, st.fills, st.fill_ms);
  for (const UploadTop &t : st.top) {
    if (t.ms <= 0.0)
      continue;
    out += fmt::format(" {:08X} {}x{}x{} format {} mips {}{} {:.1f} ms (untile {:.1f})", t.va, t.width, t.height,
                       t.depth, t.format, t.mips, t.deferred ? " deferred" : "", t.ms, t.read_ms);
  }
  return out;
}

double g_last_upload_ms = 0.0;  // tw2de (2026-11-05): the last Upload's ms ([texburst])

// tw2de (2026-12-24, atlas probe): see textures.h. One BC3 block fully
// decoded (alpha palette incl. the a0<=a1 literal 0/255 entries, colour
// palette incl. the c0<=c1 three-colour + transparent form), summed.
namespace {
void DecodeBc3Block(const uint8_t blk[16], double sum[4], uint32_t &alpha_nonzero) {
  const uint32_t a0 = blk[0], a1 = blk[1];
  uint32_t alpha_pal[8];
  alpha_pal[0] = a0;
  alpha_pal[1] = a1;
  if (a0 > a1) {
    for (uint32_t i = 1; i <= 6; ++i)
      alpha_pal[1 + i] = ((7 - i) * a0 + i * a1) / 7;
  } else {
    for (uint32_t i = 1; i <= 4; ++i)
      alpha_pal[1 + i] = ((5 - i) * a0 + i * a1) / 5;
    alpha_pal[6] = 0;
    alpha_pal[7] = 255;
  }
  const uint32_t c0 = uint32_t(blk[8]) | uint32_t(blk[9]) << 8;
  const uint32_t c1 = uint32_t(blk[10]) | uint32_t(blk[11]) << 8;
  const auto expand = [](uint32_t c, double rgb[3]) {
    const uint32_t r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
    rgb[0] = double((r << 3) | (r >> 2));
    rgb[1] = double((g << 2) | (g >> 4));
    rgb[2] = double((b << 3) | (b >> 2));
  };
  double colour_pal[4][3];
  expand(c0, colour_pal[0]);
  expand(c1, colour_pal[1]);
  if (c0 > c1) {
    for (int i = 0; i < 3; ++i) {
      colour_pal[2][i] = (2 * colour_pal[0][i] + colour_pal[1][i]) / 3;
      colour_pal[3][i] = (colour_pal[0][i] + 2 * colour_pal[1][i]) / 3;
    }
  } else {
    for (int i = 0; i < 3; ++i) {
      colour_pal[2][i] = (colour_pal[0][i] + colour_pal[1][i]) / 2;
      colour_pal[3][i] = 0;
    }
  }
  uint64_t alpha_idx = 0;
  for (int i = 0; i < 6; ++i)
    alpha_idx |= uint64_t(blk[2 + i]) << (8 * i);
  uint32_t colour_idx = 0;
  for (int i = 0; i < 4; ++i)
    colour_idx |= uint32_t(blk[12 + i]) << (8 * i);
  for (uint32_t t = 0; t < 16; ++t) {
    const uint32_t a = alpha_pal[(alpha_idx >> (3 * t)) & 7];
    const double *rgb = colour_pal[(colour_idx >> (2 * t)) & 3];
    sum[0] += rgb[0];
    sum[1] += rgb[1];
    sum[2] += rgb[2];
    sum[3] += a;
    alpha_nonzero += a != 0;
  }
}
}  // namespace

const char *Bc3AtlasVerdictName(Bc3AtlasVerdict verdict) {
  switch (verdict) {
  case Bc3AtlasVerdict::Unreadable: return "unreadable";
  case Bc3AtlasVerdict::Empty: return "empty";
  case Bc3AtlasVerdict::MaskByDesign: return "mask-by-design";
  case Bc3AtlasVerdict::ColourPresent: return "colour-present";
  case Bc3AtlasVerdict::SwappedHalvesSuspect: return "swapped-halves-suspect";
  case Bc3AtlasVerdict::Indecisive: return "indecisive";
  }
  return "?";
}

Bc3AtlasReport DecodeBc3AtlasBlocks(const uint8_t *guest_base, uint32_t extent_bytes, uint32_t width,
                                    uint32_t height, uint32_t pitch_texels, bool tiled, u32 endian,
                                    uint32_t max_sampled) {
  Bc3AtlasReport rep;
  if (!guest_base || !extent_bytes || !width || !height || !max_sampled)
    return rep;  // Unreadable: never walk unchecked (the d1ef54b extent==0 flaw)
  const uint32_t blocks_w = (width + 3) / 4, blocks_h = (height + 3) / 4;
  const uint32_t pitch_blocks = pitch_texels ? pitch_texels / 4 : blocks_w;
  if (!pitch_blocks)
    return rep;
  // Even 2D grid, at most max_sampled blocks (the old stride walk
  // sampled narrow atlases' rows unevenly).
  uint32_t step = 1;
  while (uint64_t((blocks_w + step - 1) / step) * ((blocks_h + step - 1) / step) > max_sampled)
    ++step;
  double sum[4] = {}, swapped_sum[4] = {};
  uint32_t swapped_shape = 0, swapped_alpha_nonzero = 0;
  for (uint32_t y = 0; y < blocks_h; y += step) {
    for (uint32_t x = 0; x < blocks_w; x += step) {
      const uint64_t offset = tiled ? TiledOffset2D(x, y, pitch_blocks, 4)
                                    : (uint64_t(y) * pitch_blocks + x) * 16u;
      if (offset + 16u > extent_bytes) {
        ++rep.skipped_oob;
        continue;
      }
      uint8_t blk[16];
      SwapEndian(endian, guest_base + offset, blk, sizeof(blk));
      const uint32_t a0 = blk[0], a1 = blk[1];
      const uint32_t c0 = uint32_t(blk[8]) | uint32_t(blk[9]) << 8;
      const uint32_t c1 = uint32_t(blk[10]) | uint32_t(blk[11]) << 8;
      if (!rep.sampled) {
        rep.first_a0 = a0;
        rep.first_a1 = a1;
        rep.first_c0 = c0;
        rep.first_c1 = c1;
      }
      rep.colour_ep_zero += c0 == 0 && c1 == 0;
      rep.alpha_ep_zero += a0 == 0 && a1 == 0;
      uint32_t colour_idx_bytes = 0, colour_half_bytes = 0;
      for (int i = 8; i < 16; ++i)
        colour_half_bytes |= blk[i];
      for (int i = 12; i < 16; ++i)
        colour_idx_bytes |= blk[i];
      rep.colour_index_nonzero += colour_idx_bytes != 0;
      rep.colour_blocks_nonzero += colour_half_bytes != 0;
      // Colour-first storage read as standard BC3: the "colour block" is
      // really an alpha block, so c0 packs a0|a1<<8 (equal bytes for a
      // flat mask alpha), c1 and the colour indices are alpha indices
      // (usually zero). A shape heuristic only -- it never drives a
      // swizzle or an upload change; both decodings are reported.
      swapped_shape += c1 == 0 && colour_idx_bytes == 0 && blk[8] == blk[9] && blk[8] != 0;
      uint32_t alpha_nonzero = 0;
      DecodeBc3Block(blk, sum, alpha_nonzero);
      rep.alpha_texels_nonzero += alpha_nonzero;
      rep.alpha_blocks_nonzero += alpha_nonzero != 0;
      uint8_t swapped[16];
      std::memcpy(swapped, blk + 8, 8);
      std::memcpy(swapped + 8, blk, 8);
      uint32_t swapped_alpha = 0;
      DecodeBc3Block(swapped, swapped_sum, swapped_alpha);
      swapped_alpha_nonzero += swapped_alpha;
      ++rep.sampled;
    }
  }
  if (!rep.sampled)
    return rep;
  rep.texels = rep.sampled * 16;
  rep.mean_r = sum[0] / rep.texels;
  rep.mean_g = sum[1] / rep.texels;
  rep.mean_b = sum[2] / rep.texels;
  rep.mean_a = sum[3] / rep.texels;
  rep.swapped_mean_r = swapped_sum[0] / rep.texels;
  rep.swapped_mean_g = swapped_sum[1] / rep.texels;
  rep.swapped_mean_b = swapped_sum[2] / rep.texels;
  rep.swapped_mean_a = swapped_sum[3] / rep.texels;
  const bool colour_zero = rep.colour_ep_zero == rep.sampled;
  const bool swapped_dense = swapped_alpha_nonzero * 2 > rep.texels;
  // tw2de (2026-12-24, build 569): no alpha-density gate on the mask
  // verdict. The main 256x256 UI atlas decoded colour_ep_zero 4096/4096
  // with alpha texels nonzero 23904/65536 (36%, mean alpha 21.6) -- a
  // glyph atlas is mostly empty by design -- so AlphaDense (>50%)
  // classified it indecisive and withheld the AAAA view 566 had applied
  // (eff_swz 688, glyphs sampled (0,0,0,a)). Colour endpoints all zero
  // means decoded RGB is exactly 0 at every texel whatever the alpha
  // density; any nonzero alpha is a mask, and AAAA cannot destroy
  // colour that is not there. The still-filling guard lives in the
  // bind probe instead: a non-dense mask is applied but re-probed, so
  // colour arriving later in place still drops the verdict.
  if (colour_zero && rep.alpha_texels_nonzero == 0)
    rep.verdict = Bc3AtlasVerdict::Empty;
  else if (colour_zero)
    rep.verdict = Bc3AtlasVerdict::MaskByDesign;
  else if (swapped_shape * 10 >= rep.sampled * 9 && swapped_dense &&
           (rep.swapped_mean_r + rep.swapped_mean_g + rep.swapped_mean_b) > 0)
    rep.verdict = Bc3AtlasVerdict::SwappedHalvesSuspect;
  else if (!colour_zero)
    rep.verdict = Bc3AtlasVerdict::ColourPresent;
  else
    rep.verdict = Bc3AtlasVerdict::Indecisive;
  return rep;
}

namespace {
// tw2de (2026-12-24, atlas probe): report every BC3 upload, any VA (no
// hardcoded atlas addresses), on every upload path: Upload() below for
// immediate reads, FlushTextureFillsLocked for deferred ones. Refresh/
// lock/dynamic re-uploads all funnel through those two, so an atlas
// uploaded empty and filled later is re-reported when its verdict or
// endpoint proportions change (no first-upload stale-empty bias).
// Log-only; identity table + change detection + line cap bound the cost.
void NoteBc3AtlasUpload(uint32_t va, const TextureFetch &fetch, uint32_t host_format, const char *path,
                        int uploaded, int gpu_written, int empty_upload) {
  const u32 guest_format = u32(fetch.Format());
  if (guest_format != 20u && guest_format != 53u)
    return;
  u32 w = 0, h = 0, d = 0;
  fetch.Size(w, h, d);
  const TextureLevelLayout level = GetTextureLevelLayout(fetch, 0);
  const uint32_t data = (level.page << 12) + level.offset;
  uint32_t pages[2] = {}, sizes[2] = {};
  TextureGuestExtent(fetch, pages, sizes);
  // Bytes from 'data', not from the page: the old probe over-read by
  // level.offset and skipped the clamp entirely when sizes[0] was 0.
  const uint32_t extent = sizes[0] > level.offset ? sizes[0] - level.offset : 0;
  const auto *base = data >= 0x1000u && extent ? GuestPhysicalPtr<const uint8_t>(data) : nullptr;
  const Bc3AtlasReport rep =
      DecodeBc3AtlasBlocks(base, extent, w, h, level.pitch_texels, fetch.Tiled(), fetch.Endian(), 4096);
  struct Seen {
    uint32_t va = 0, data = 0, w = 0, h = 0, format = 0, endian = 0;
    uint32_t verdict = ~0u, colour_ep_zero = 0, alpha_texels_nonzero = 0;
  };
  static Seen seen[512] = {};
  static std::atomic<unsigned> seen_count{0}, seen_next{0}, said{0};
  Seen *slot = nullptr;
  for (unsigned i = 0, n = seen_count.load(std::memory_order_relaxed); i < n && i < 512; ++i)
    if (seen[i].va == va && seen[i].data == data && seen[i].w == w && seen[i].h == h &&
        seen[i].format == guest_format && seen[i].endian == fetch.Endian())
      slot = &seen[i];
  const bool changed = !slot || slot->verdict != u32(rep.verdict) ||
                       slot->colour_ep_zero != rep.colour_ep_zero ||
                       slot->alpha_texels_nonzero != rep.alpha_texels_nonzero;
  if (!changed)
    return;
  if (!slot) {
    if (seen_count.load(std::memory_order_relaxed) < 512)
      slot = &seen[seen_count.fetch_add(1, std::memory_order_relaxed)];
    else
      slot = &seen[seen_next.fetch_add(1, std::memory_order_relaxed) % 512];
  }
  *slot = Seen{va, data, w, h, guest_format, fetch.Endian(), u32(rep.verdict), rep.colour_ep_zero,
               rep.alpha_texels_nonzero};
  if (said.fetch_add(1, std::memory_order_relaxed) >= 256)
    return;
  char line[640];
  std::snprintf(line, sizeof(line),
                "atlas bc3 %08X: %s data %08X %ux%u %s pitch %u guest format %u host format %u endian %u "
                "swizzle %03X verdict %s | sampled %u skipped_oob %u colour_ep_zero %u alpha_ep_zero %u "
                "colour_index_nonzero %u alpha_texels_nonzero %u/%u | decoded mean %.1f,%.1f,%.1f,%.1f "
                "swapped mean %.1f,%.1f,%.1f,%.1f | first a0 %u a1 %u c0 %04X c1 %04X | uploaded %d "
                "gpu_written %d empty_upload %d frame %llu",
                va, path, data, w, h, fetch.Tiled() ? "tiled" : "linear", level.pitch_texels, guest_format,
                host_format, fetch.Endian(), fetch.Swizzle(), Bc3AtlasVerdictName(rep.verdict), rep.sampled,
                rep.skipped_oob, rep.colour_ep_zero, rep.alpha_ep_zero, rep.colour_index_nonzero,
                rep.alpha_texels_nonzero, rep.texels, rep.mean_r, rep.mean_g, rep.mean_b, rep.mean_a,
                rep.swapped_mean_r, rep.swapped_mean_g, rep.swapped_mean_b, rep.swapped_mean_a, rep.first_a0,
                rep.first_a1, rep.first_c0, rep.first_c1, uploaded, gpu_written, empty_upload,
                (unsigned long long)g_frame);
  TW2_PortLog(line);
}
}  // namespace


namespace {

bool UploadUntimed(HostTexture &t, const TextureFetch &fetch, bool defer_read);

// tw2de (2026-10-28): UploadUntimed, timed.
// TW2 (2026-11-13, tw2de_diag_tex_made): every upload by texture, and the deferred fills' bytes; a 10 s summary.
namespace {
struct TexUploadEntry {
  uint32_t count = 0, deferred = 0, fmt = 0, w = 0, h = 0, mips = 0, flags = 0;
  uint64_t bytes = 0;
  double ms = 0.0;
};
std::unordered_map<uint32_t, TexUploadEntry> g_tex_upload_diag;
uint64_t g_tex_fill_diag[3];  // fills, blocks rows x width (texel blocks), ns
uint64_t g_row_upload_diag[4];  // partial uploads, their rows, the rows of the textures, whole uploads instead
void TexUploadReport(bool force_entry);
void TexUploadDiag(const HostTexture &t, const TextureFetch &fetch, bool defer_read, double ms) {
  TexUploadEntry &e = g_tex_upload_diag[t.guest_va];
  ++e.count;
  e.deferred += defer_read;
  e.fmt = u32(t.guest_format);
  e.w = t.width;
  e.h = t.height;
  e.mips = t.mip_levels;
  e.flags = (t.dynamic ? 1u : 0u) | (t.lock_driven ? 2u : 0u) | (fetch.Tiled() ? 4u : 0u) | (t.gpu_written ? 8u : 0u);
  e.ms += ms;
  u32 pages[2] = {}, sizes[2] = {};
  TextureGuestExtent(fetch, pages, sizes);
  e.bytes = uint64_t(sizes[0]) + sizes[1];
  TexUploadReport(false);
}
void TexUploadReport(bool) {
  static auto last = std::chrono::steady_clock::now();
  static uint64_t first_frame = g_frame;
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::seconds(10))
    return;
  std::vector<std::pair<uint32_t, TexUploadEntry>> top(g_tex_upload_diag.begin(), g_tex_upload_diag.end());
  std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) {
    return a.second.bytes * a.second.count > b.second.bytes * b.second.count;
  });
  uint64_t uploads = 0, bytes = 0;
  double all_ms = 0.0;
  for (const auto &u : top) {
    uploads += u.second.count;
    bytes += u.second.bytes * u.second.count;
    all_ms += u.second.ms;
  }
  std::string line;
  for (size_t i = 0; i < top.size() && i < 14; ++i) {
    const TexUploadEntry &u = top[i].second;
    line += fmt::format(" | {:08X} x{} ({} deferred) fmt {} {}x{} mips {} {} KB flags {:X} {:.1f} ms", top[i].first,
                        u.count, u.deferred, u.fmt, u.w, u.h, u.mips, u.bytes >> 10, u.flags, u.ms);
  }
  RGPU_INFO("[texupload] {} frames: {} uploads of {} textures, {:.1f} MB of guest data, {:.1f} ms recording; deferred "
            "fills {} in {:.1f} ms; dynamic textures by rows: {} uploads of {} rows of {} ({} whole instead){}",
            g_frame - first_frame, uploads, top.size(), double(bytes) / (1 << 20), all_ms, g_tex_fill_diag[0],
            double(g_tex_fill_diag[2]) / 1e6, g_row_upload_diag[0], g_row_upload_diag[1], g_row_upload_diag[2],
            g_row_upload_diag[3], line);
  g_tex_upload_diag.clear();
  g_tex_fill_diag[0] = g_tex_fill_diag[1] = g_tex_fill_diag[2] = 0;
  g_row_upload_diag[0] = g_row_upload_diag[1] = g_row_upload_diag[2] = g_row_upload_diag[3] = 0;
  first_frame = g_frame;
  last = now;
}
}  // namespace

bool Upload(HostTexture &t, const TextureFetch &fetch, bool defer_read) {
  const auto start = std::chrono::steady_clock::now();
  g_upload_read_ms = 0.0;
  const bool ok = UploadUntimed(t, fetch, defer_read);
  // tw2de (2026-12-24, atlas probe): immediate reads are probed here,
  // after the guest bytes were consumed; deferred reads are probed in
  // FlushTextureFillsLocked when they are actually read.
  if (ok && !defer_read)
    NoteBc3AtlasUpload(t.guest_va, fetch, u32(t.host_format), "upload", int(t.uploaded),
                       int(t.gpu_written), int(t.empty_upload));
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
  g_texture_upload_ns.fetch_add(uint64_t(ns), std::memory_order_relaxed);
  // tw2de (2026-10-28): TakeTextureUploadReport.
  const double ms = double(ns) / 1e6;
  g_last_upload_ms = ms;  // tw2de (2026-11-05, [texburst])
  if (REXCVAR_GET(tw2de_diag_tex_made))  // TW2 (2026-11-13)
    TexUploadDiag(t, fetch, defer_read, ms);
  UploadStats &st = g_upload_stats;
  ++st.count;
  st.deferred += defer_read;
  st.ms += ms;
  st.read_ms += g_upload_read_ms;
  for (int i = 0; i < 4; ++i) {
    if (ms > st.top[i].ms) {
      for (int j = 3; j > i; --j)
        st.top[j] = st.top[j - 1];
      st.top[i] = {ms, g_upload_read_ms, t.guest_va, t.width, t.height, t.depth, t.mip_levels,
                   u32(t.guest_format), defer_read};
      break;
    }
  }
  return ok;
}

// Records the copies of every level into 't'. The guest data is read now, or
// when the command list is submitted if 'defer_read'.
bool UploadUntimed(HostTexture &t, const TextureFetch &fetch, bool defer_read) {
  // tw2de (2026-10-25): the game's font atlases get a language pack's characters before their first read.
  // tw2de (2026-10-25): and the pack's translated pictures (cpu/tw2de_images.cpp) over the game's textures; a
  // larger picture (the texture made larger in its header) is uploaded from its own blocks, not from guest memory.
  const std::vector<uint8_t> *picture = nullptr;
  if (t.mip_levels == 1 && t.depth == 1 &&
      (tw2de::GlyphsActive() || tw2de::ImagesActive() || tw2de::SwitchButtonsActive())) {
    const TextureLevelLayout base = GetTextureLevelLayout(fetch, 0);
    if (base.page && !base.in_tail) {
      auto *data = const_cast<uint8_t *>(GuestPhysicalPtr<const uint8_t>((base.page << 12) + base.offset));
      if (fetch.Format() == GpuTextureFormat::FmtDXT1 && fetch.Tiled() && base.pitch_texels == t.width)
        tw2de::GlyphsPatchAtlas(data, t.width, t.height);
      tw2de::SwitchButtonsPatch(data, u32(fetch.Format()), t.width, t.height, fetch.Tiled());  // tw2de: the buttons
      picture = tw2de::ImagesPatch(data, u32(fetch.Format()), t.width, t.height, fetch.Tiled(), base.pitch_texels);
      if (picture && (t.info.conversion != TexelConversion::Copy || t.info.decoded_blocks))
        picture = nullptr;  // only a format the host has (DXT1 / DXT5 blocks as they are)
      // tw2de (2026-10-30, tw2de_memexport_zero_copy): the patches wrote guest memory from this thread and marked
      // no store card: cleaned to memory before the GPU untiles the level from it (PlanExportUntile).
      GuestRangeWrittenByHostLocked((base.page << 12) + base.offset, base.slice_bytes * std::max(1u, t.depth));
    }
  }
  // tw2de (2026-10-25, tw2de_diag_texture_sources): which game file the base level's data came from, logged once.
  if (tw2de::TextureSourcesOn()) {
    const TextureLevelLayout base = GetTextureLevelLayout(fetch, 0);
    if (base.page)
      tw2de::TextureSourcesNoteUpload(t.guest_va, (base.page << 12) + base.offset,
                                       base.slice_bytes * std::max(1u, t.depth), t.width, t.height, t.depth,
                                       u32(fetch.Format()), t.mip_levels, fetch.Tiled(), g_frame);
  }
  // tw2de (2026-10-27): the levels with pending memexport results, from their windows on the GPU.
  ExportUntilePlan export_plan;
  const bool from_exports = !picture && PlanExportUntile(fetch, export_plan);
  // tw2de (2026-11-05): every pending level from its window (HostTexture::export_adopt), unless one falls back.
  bool all_from_windows = from_exports && export_plan.complete;
  t.export_adopt = false;
  // tw2de (2026-10-19, render-thread proposal 1): the interval the guest bytes are read in: now, or at the next
  // kick's flush (FlushTextureFillsLocked, right after FlushVertexFillsLocked starts a new interval; a later one is
  // only more cautious).
  t.read_interval = CardsInterval() + (defer_read ? 1 : 0);
  // tw2de (2026-10-19, render-thread proposal 3): no g_texture_epoch bump: an upload changes content, not a binding.
  t.resolve_signature = 0;  // tw2de (tw2de_renut_resolve_skip): not what a resolve left any more
  u32 block_width, block_height;
  FormatBlockSize(fetch.Format(), block_width, block_height);

  auto &s = State();
  plume::RenderCommandList *cmd = s.command_list;
  static const uint32_t kProfileLabel = gpu_profile::Label("texture uploads");
  gpu_profile::Mark(s, kProfileLabel);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::COPY_DEST));
  t.layout = plume::RenderTextureLayout::COPY_DEST;

  const bool is_3d_data = fetch.Dimension() == TextureDimension::Tex3D;
  // tw2de (2026-11-05, GPU untile): a tiled 2D or cube texture whose blocks are copied as they are (the formats the
  // memexport untile kernel takes: PlanExportUntile's) has its larger levels untiled on the GPU: the CPU copies their
  // tiled storage (a straight copy, about a quarter of the untile's time) and stream_convert_cs untiles and swaps it.
  // Run 8b92fd2c: CPU untiling was 35-48 ms of each burst's 36-69 ms of uploads. Read at record time, as before.
  static const bool cpu_untile = REXCVAR_GET(tw2de_diag_cpu_untile);
  const TextureFormatInfo &tinfo = t.info;
  // F46 (perf beyond F43): the IsDeko3D() gate left Android/Vulkan
  // CPU-untiling every large tiled level of a streaming burst,
  // although the pipeline, shader and barriers are backend-generic
  // (src/tw2_gpu_untile.h). Vulkan takes the GPU path now; D3D12
  // and the tw2-no-gpu-untile.txt opt-out keep the CPU untile.
  const tw2_gpu_untile::Backend untile_backend = IsDeko3D() ? tw2_gpu_untile::Backend::Deko3D
                                                 : IsVulkan() ? tw2_gpu_untile::Backend::Vulkan
                                                              : tw2_gpu_untile::Backend::D3D12;
  const bool gpu_untile = !cpu_untile &&
                          tw2_gpu_untile::BackendOn(untile_backend, TW2_FlagFilePresent("tw2-no-gpu-untile.txt")) &&
                          !picture && !defer_read && fetch.Tiled() && !is_3d_data && !fetch.Stacked() &&
                          (fetch.Dimension() == TextureDimension::Tex2D || fetch.Dimension() == TextureDimension::Cube) &&
                          tinfo.conversion == TexelConversion::Copy && !tinfo.decoded_blocks &&
                          tinfo.host != plume::RenderFormat::UNKNOWN &&
                          tinfo.host_block_bytes == tinfo.guest_block_bytes;
  // Host array layers (cube faces, stacked layers); a stacked texture's extra
  // layer (StackedLayers) repeats its last one.
  const uint32_t slices = is_3d_data ? 1 : t.stacked ? StackedLayers(t) : t.depth;
  const uint32_t bs = t.info.block_size;
  // tw2de (2026-11-06): the levels too small for ReadLevelParallel's bands (mips, the packed tail, small textures),
  // read after the loop by the render thread and the copy helpers, a level each in turn (the staging is only read by
  // the GPU when the list runs). Run af454352: an area entry's 97 uploads untiled 14.3 ms on the CPU, the large levels on
  // the GPU already.
  struct SmallRead {
    LevelSource src;
    uint32_t blocks_w, blocks_h, d, row_pitch, slice_pitch;
    uint8_t *dst;
    uint64_t bytes;
  };
  std::vector<SmallRead> small_reads;
  for (uint32_t level = 0; level < t.mip_levels; ++level) {
    const uint32_t w = std::max(1u, t.width >> level);
    const uint32_t h = std::max(1u, t.height >> level);
    const uint32_t d = is_3d_data ? std::max(1u, t.depth >> level) : 1;
    const uint32_t blocks_w = (w + bs - 1) / bs;
    const uint32_t blocks_h = (h + bs - 1) / bs;

    // Where the level lives: base or mip memory, possibly inside the packed tail.
    const TextureLevelLayout layout = GetTextureLevelLayout(fetch, level);
    const uint32_t page = layout.page;
    // work1022d checker census (log-only, no behaviour change, no
    // flag -- bounded like [checker1013]): the guest packed mip
    // tail's deepest levels carry tail_z=4 (MipTailCoords level>=3
    // with texel offset <4: the 2x2/1x1 levels of a square chain),
    // but no upload path honours z for a tiled 2D texture --
    // ReadLevel's tiled branch never reads src.z_offset, the GPU
    // untile takes x/y blocks only, and PlanExportUntile likewise;
    // only the linear branch folds z into the byte offset. So a
    // tiled tail_z level uploads whatever sits at the tail origin
    // (another level's blocks) as its distant-average colour.
    // [checker1008] logs tail_z only for bc3_chain textures, the
    // population the sidecar replaces; the exposed population --
    // chained BC1/BC2/BC5/R8G8/RGBA8 and alpha-mask/BaseMap BC3
    // still sampling the guest tail -- is counted nowhere. Count
    // uploaded levels (re-uploads included, stated in the line;
    // main UploadUntimed path only, dirty-rows/dump paths excluded
    // by construction) split in-tail / tiled / linear / z!=0 /
    // BC3-vs-other / packed-base level 0 / strip aspect>=4 /
    // non-2D, with the priced cell non-bc3-z-tiled named, and the
    // first 16 priced-cell uploads named by VA. Log-spaced
    // 1/100/1k/10k/100k on in-tail level-uploads.
    {
      static std::atomic<unsigned long long> tail1022_levels{0},
          tail1022_in_tail{0}, tail1022_tiled{0}, tail1022_linear{0},
          tail1022_z{0}, tail1022_z_tiled{0}, tail1022_z_linear{0},
          tail1022_bc3{0}, tail1022_non_bc3{0},
          tail1022_non_bc3_z_tiled{0}, tail1022_packed_base{0},
          tail1022_strip{0}, tail1022_non2d{0};
      tail1022_levels.fetch_add(1, std::memory_order_relaxed);
      if (layout.in_tail) {
        const unsigned long long n1022 =
            tail1022_in_tail.fetch_add(1, std::memory_order_relaxed) + 1;
        const bool tiled1022 = fetch.Tiled();
        const bool bc3_1022 = u32(t.guest_format) == 20u;
        if (tiled1022)
          tail1022_tiled.fetch_add(1, std::memory_order_relaxed);
        else
          tail1022_linear.fetch_add(1, std::memory_order_relaxed);
        if (layout.tail_z) {
          tail1022_z.fetch_add(1, std::memory_order_relaxed);
          if (tiled1022)
            tail1022_z_tiled.fetch_add(1, std::memory_order_relaxed);
          else
            tail1022_z_linear.fetch_add(1, std::memory_order_relaxed);
        }
        if (bc3_1022)
          tail1022_bc3.fetch_add(1, std::memory_order_relaxed);
        else
          tail1022_non_bc3.fetch_add(1, std::memory_order_relaxed);
        if (!bc3_1022 && layout.tail_z && tiled1022) {
          const unsigned long long cell1022 =
              tail1022_non_bc3_z_tiled.fetch_add(
                  1, std::memory_order_relaxed) +
              1;
          if (cell1022 <= 16) {
            char line[256];
            std::snprintf(line, sizeof(line),
                          "[tail1022] priced-cell upload %08X fmt %u "
                          "%ux%u level %u of %u tail %u,%u,%u tiled %d "
                          "page %05X (tiled read ignores tail_z, "
                          "log-only)",
                          t.guest_va, u32(t.guest_format), t.width,
                          t.height, level, t.mip_levels,
                          layout.tail_x_blocks, layout.tail_y_blocks,
                          layout.tail_z, int(tiled1022), layout.page);
            TW2_PortLog(line);
          }
        }
        if (level == 0)
          tail1022_packed_base.fetch_add(1, std::memory_order_relaxed);
        if (std::max(t.width, t.height) >=
            4u * std::max(1u, std::min(t.width, t.height)))
          tail1022_strip.fetch_add(1, std::memory_order_relaxed);
        if (fetch.Dimension() != TextureDimension::Tex2D || t.stacked)
          tail1022_non2d.fetch_add(1, std::memory_order_relaxed);
        if (n1022 == 1 || n1022 == 100 || n1022 == 1000 ||
            n1022 == 10000 || n1022 % 100000 == 0) {
          auto load1022 = [](const std::atomic<unsigned long long> &a) {
            return (unsigned long long)a.load(std::memory_order_relaxed);
          };
          char line[512];
          std::snprintf(
              line, sizeof(line),
              "[tail1022] level-uploads %llu in-tail %llu tiled %llu "
              "linear %llu z-nz %llu z-tiled %llu z-linear %llu bc3 "
              "%llu non-bc3 %llu non-bc3-z-tiled %llu packed-base "
              "%llu strip %llu non2d %llu (re-uploads counted, "
              "log-only census)",
              load1022(tail1022_levels), n1022, load1022(tail1022_tiled),
              load1022(tail1022_linear), load1022(tail1022_z),
              load1022(tail1022_z_tiled), load1022(tail1022_z_linear),
              load1022(tail1022_bc3), load1022(tail1022_non_bc3),
              load1022(tail1022_non_bc3_z_tiled),
              load1022(tail1022_packed_base), load1022(tail1022_strip),
              load1022(tail1022_non2d));
          TW2_PortLog(line);
        }
      }
    }
    if (!page) {
      // Batch 10 (audit M S3 / B15): this level is silently skipped -- it
      // stays undefined/black while the upload still returns true, so a
      // partial-upload black region had no named suspect in the log.
      // Capped port log only; the skip itself is unchanged.
      static std::atomic<unsigned> said{0};
      const unsigned total = said.fetch_add(1, std::memory_order_relaxed) + 1;
      if (total <= 32 || total % 256 == 0) {
        char line[240];
        std::snprintf(line, sizeof(line),
                      "texture upload level skipped: layout.page==0 va %08X %ux%u format %u "
                      "level %u of %u (level left undefined/black, upload still succeeds; %u so far)",
                      t.guest_va, t.width, t.height, u32(fetch.Format()), level, t.mip_levels, total);
        TW2_PortLog(line);
      }
      continue;
    }
    LevelSource src;
    src.pitch_blocks = layout.pitch_texels / block_width;
    src.height_blocks = layout.height / block_height;
    src.x_blocks = layout.tail_x_blocks;
    src.y_blocks = layout.tail_y_blocks;
    src.z_offset = layout.tail_z;
    const uint32_t level_offset = layout.offset;

    const uint32_t row_bytes = blocks_w * t.info.host_block_bytes;
    // Footprint rows are 256-byte aligned: rows of blocks, or for decoded
    // blocks each of the block_size texel rows a row of blocks holds.
    const uint32_t row_align = t.info.decoded_blocks ? 256u * bs : 256u;
    const uint32_t row_pitch = (row_bytes + row_align - 1) / row_align * row_align;
    const uint32_t slice_pitch = row_pitch * blocks_h;
    for (uint32_t slice = 0; slice < slices; ++slice) {
      const uint32_t guest_slice = std::min(slice, t.depth - 1);
      src.base = GuestPhysicalPtr<const uint8_t>((page << 12) + level_offset +
                                                 guest_slice * layout.slice_bytes);
      // tw2de (2026-10-27): a level with pending memexport results, untiled from its window on the GPU.
      const bool pending_level = from_exports && level < export_plan.count && export_plan.gpu[level];
      if (pending_level && !(slices == export_plan.slices && d == 1))
        all_from_windows = false;  // tw2de (2026-11-05): a pending level read from guest memory below
      if (pending_level && slices == export_plan.slices && d == 1) {
        ExportUntile u = export_plan.levels[level];
        u.row_pitch = row_pitch;
        u.source_offset += uint64_t(guest_slice) * export_plan.slice_bytes[level];  // a cube map's face
        plume::RenderBufferReference rows;
        if (!UntileFromExportLocked(u, rows))
          all_from_windows = false;  // read from guest memory below: what it has now
        else {
          cmd = s.command_list;  // the same list (a dispatch does not submit)
          const uint32_t copy_w = std::min(blocks_w * bs, std::max(1u, t.alloc_width >> level));
          const uint32_t copy_h = std::min(blocks_h * bs, std::max(1u, t.alloc_height >> level));
          const uint32_t row_texels = row_pitch / t.info.host_block_bytes * bs;
          cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(t.texture.get(), level, slice),
                                 plume::RenderTextureCopyLocation::PlacedFootprint(rows.ref, t.info.host, copy_w,
                                                                                   copy_h, 1, row_texels, rows.offset),
                                 0, 0, 0, nullptr);
          continue;
        }
      }
      // tw2de (build 616 untile audit; build 622 guard DEFAULT ON, same-APK
      // escape tw2-no-untile-guard.txt, restart to toggle): the two
      // conditional GPU-untile defects (build616-swizzle-untile.md) now take
      // the CPU untile (ReadLevel reads guest memory directly, same
      // TiledOffset2D math) instead of only logging:
      // (a) the tiled extent align32(pitch_blocks)*align32(blocks_h)*gbpb
      // past the slice_bytes copied to the GPU (pitch_blocks not a multiple
      // of 32: the kernel then reads the rows region, not guest bytes --
      // stale/garbage 32x32 macro blocks, checker-shaped);
      // (b) a dispatch past 65535 workgroups (the Vulkan minimum
      // maxComputeWorkGroupCount.x; seed mode caps, untile did not).
      // Identity for every level that does not hit (a)/(b); a hit pays the
      // CPU untile for that level only.
      bool gpu_untile_unsafe = false;
      if (gpu_untile && d == 1 && layout.slice_bytes &&
          tw2_gpu_untile::LevelEligible(uint64_t(blocks_w) * blocks_h * tinfo.guest_block_bytes,
                                        tinfo.guest_block_bytes)) {
        const uint64_t tiled_extent = uint64_t((src.pitch_blocks + 31u) & ~31u) *
                                      ((blocks_h + 31u) & ~31u) * tinfo.guest_block_bytes;
        const uint64_t vertices = uint64_t(blocks_w) * blocks_h;
        if (tiled_extent > layout.slice_bytes || vertices > 65535ull * 64ull) {
          static const bool no_untile_guard = TW2_FlagFilePresent("tw2-no-untile-guard.txt");
          gpu_untile_unsafe = !no_untile_guard;
          static std::atomic<unsigned> untile_said{0};
          if (untile_said.fetch_add(1, std::memory_order_relaxed) < 16) {
            char line[384];
            std::snprintf(line, sizeof(line),
                          "[untile] gpu level va %08X fmt %u %ux%u level %u pitch_blocks %u blocks %ux%u "
                          "slice_bytes %u tiled_extent %llu vertices %llu frame %llu -> %s",
                          t.guest_va, u32(fetch.Format()), t.width, t.height, level, src.pitch_blocks,
                          blocks_w, blocks_h, layout.slice_bytes,
                          static_cast<unsigned long long>(tiled_extent),
                          static_cast<unsigned long long>(vertices),
                          static_cast<unsigned long long>(g_frame),
                          gpu_untile_unsafe ? "CPU untile (build622 guard)"
                                            : "GPU untile (tw2-no-untile-guard.txt)");
            TW2_PortLog(line);
          }
        }
      }
      // tw2de (2026-11-05, GPU untile).
      if (gpu_untile && !gpu_untile_unsafe && d == 1 && layout.slice_bytes &&
          tw2_gpu_untile::LevelEligible(uint64_t(blocks_w) * blocks_h * tinfo.guest_block_bytes,
                                        tinfo.guest_block_bytes)) {
        ExportUntile u;
        u.pitch_blocks = src.pitch_blocks;
        u.x_blocks = src.x_blocks;
        u.y_blocks = src.y_blocks;
        u.blocks_w = blocks_w;
        u.blocks_h = blocks_h;
        u.log2_block_bytes = u32(std::countr_zero(tinfo.guest_block_bytes));
        u.endian = fetch.Endian();
        u.row_pitch = row_pitch;
        plume::RenderBufferReference rows;
        const auto copy_start = std::chrono::steady_clock::now();
        if (UntileFromGuestLocked(u, src.base, layout.slice_bytes, rows)) {
          ++g_texburst.gpu_levels;
          g_texburst.gpu_bytes += layout.slice_bytes;
          NoteGpuUntileLevel(layout.slice_bytes);  // F46: engagement counter + log
          g_texburst.gpu_copy_ms +=
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copy_start).count();
          cmd = s.command_list;  // the same list (a dispatch does not submit)
          const uint32_t copy_w = std::min(blocks_w * bs, std::max(1u, t.alloc_width >> level));
          const uint32_t copy_h = std::min(blocks_h * bs, std::max(1u, t.alloc_height >> level));
          const uint32_t row_texels = row_pitch / t.info.host_block_bytes * bs;
          cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(t.texture.get(), level, slice),
                                 plume::RenderTextureCopyLocation::PlacedFootprint(rows.ref, t.info.host, copy_w,
                                                                                   copy_h, 1, row_texels, rows.offset),
                                 0, 0, 0, nullptr);
          continue;
        }
      }
      UploadAllocation staging = s.uploads[s.frame].Allocate(uint64_t(slice_pitch) * d, 512);
      if (!staging)
        return false;
      auto *dst = static_cast<uint8_t *>(staging.cpu);
      if (picture && level == 0 && slice == 0 && picture->size() >= size_t(blocks_w) * blocks_h * t.info.host_block_bytes) {
        for (uint32_t y = 0; y < blocks_h; ++y)  // tw2de (2026-10-25): a language pack's larger picture
          std::memcpy(dst + size_t(y) * row_pitch, picture->data() + size_t(y) * blocks_w * t.info.host_block_bytes,
                      size_t(blocks_w) * t.info.host_block_bytes);
      } else if (defer_read) {
        PendingFill fill{t.info, fetch, src, blocks_w, blocks_h, d, dst, row_pitch, slice_pitch};
        if (level == 0 && slice == 0) {
          fill.probe_va = t.guest_va;
          fill.probe_host_format = u32(t.host_format);
        }
        g_pending_fills.push_back(fill);
      }
      else if (!LevelIsLarge(t.info, blocks_w, blocks_h, d)) {
        small_reads.push_back({src, blocks_w, blocks_h, d, row_pitch, slice_pitch, dst,
                               uint64_t(blocks_w) * blocks_h * d * t.info.guest_block_bytes});
      } else {
        const auto read_start = std::chrono::steady_clock::now();  // tw2de (2026-10-28)
        ReadLevelParallel(t.info, fetch, src, blocks_w, blocks_h, d, dst, row_pitch, slice_pitch);
        g_upload_read_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - read_start).count();
      }
      // Footprints are in texels, block-aligned for compressed formats. Decoded
      // blocks are plain texels, so a level smaller than a block (a small mip)
      // takes only its own part of the decoded block.
      const uint32_t copy_w = std::min(blocks_w * bs, std::max(1u, t.alloc_width >> level));
      const uint32_t copy_h = std::min(blocks_h * bs, std::max(1u, t.alloc_height >> level));
      const plume::RenderBox level_box(0, 0, int32_t(copy_w), int32_t(copy_h), 0, int32_t(d));
      // plume's Vulkan copy takes its extent from the footprint and ignores the
      // box, and Vulkan allows no extent past the level (a compressed one ends
      // at the level's edge instead of a block's): the footprint is the level's
      // part there. D3D12 wants block-aligned footprints, cut by the box.
      const bool vulkan = UsesVulkanBindings();  // tw2de: deko3d copies as Vulkan does (the level's extent)
      const uint32_t row_texels = row_pitch / t.info.host_block_bytes * bs;
      if (vulkan && d > 1 && copy_h != blocks_h * bs) {
        // The footprint's height is also its rows per depth slice there, which
        // the staging has blocks_h * bs of: one depth slice at a time.
        for (uint32_t z = 0; z < d; ++z) {
          cmd->copyTextureRegion(
              plume::RenderTextureCopyLocation::Subresource(t.texture.get(), level, slice),
              plume::RenderTextureCopyLocation::PlacedFootprint(
                  staging.ref.ref, t.info.host, copy_w, copy_h, 1, row_texels,
                  staging.ref.offset + uint64_t(z) * slice_pitch),
              0, 0, z, nullptr);
        }
      } else {
        cmd->copyTextureRegion(
            plume::RenderTextureCopyLocation::Subresource(t.texture.get(), level, slice),
            plume::RenderTextureCopyLocation::PlacedFootprint(
                staging.ref.ref, t.info.host, vulkan ? copy_w : blocks_w * bs,
                vulkan ? copy_h : blocks_h * bs, d, row_texels, staging.ref.offset),
            0, 0, 0, !vulkan && t.info.decoded_blocks ? &level_box : nullptr);
      }
    }
  }
  if (!small_reads.empty()) {
    const auto read_start = std::chrono::steady_clock::now();
    uint64_t small_bytes = 0;
    for (const SmallRead &r : small_reads)
      small_bytes += r.bytes;
    auto read_one = [&](const SmallRead &r) {
      ReadLevel(t.info, fetch, r.src, r.blocks_w, r.blocks_h, r.d, r.dst, r.row_pitch, r.slice_pitch);
    };
    if (small_reads.size() < 2 || small_bytes < kSmallReadsParallelBytes) {
      for (const SmallRead &r : small_reads)
        read_one(r);
    } else {
      // The largest first, so the last pieces taken are the short ones.
      std::sort(small_reads.begin(), small_reads.end(),
                [](const SmallRead &a, const SmallRead &b) { return a.bytes > b.bytes; });
      std::atomic<size_t> next{0};
      const std::function<void(u32)> part = [&](u32) {
        for (size_t k; (k = next.fetch_add(1, std::memory_order_relaxed)) < small_reads.size();)
          read_one(small_reads[k]);
      };
      RunOnCopyHelpers(part);
    }
    g_upload_read_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - read_start).count();
    g_small_read_levels += uint32_t(small_reads.size());
  }
  t.export_adopt = all_from_windows;  // tw2de (2026-11-05)
  return true;
}

// The host levels a scaled resolve destination gets (HostTexture::extra_levels):
// down to a texel of at least the guest's.
uint32_t ExtraLevels(RenderScale scale) {
  const float factor = scale.Factor();
  return factor > 4.0f ? 3 : factor > 2.0f ? 2 : factor > 1.0f ? 1 : 0;
}

// swap_red_blue: the content was stored with X and Z exchanged (a guest
// resolve does that when the destination's X swizzle is not X). 'scale': see
// HostTexture::scale (content the GPU writes only). host_levels: a color
// resolve destination, which gets HostTexture::extra_levels when it is a
// scaled 2D one.
bool Create(HostTexture &t, const TextureFetch &fetch, bool render_target,
            plume::RenderFormat rt_format, bool swap_red_blue = false, RenderScale scale = {},
            bool host_levels = false, bool single_level = false) {
  ++g_texture_epoch;  // tw2de (CPU proposal 2)
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  t.dimension = HostDimension(fetch);
  t.guest_format = fetch.Format();
  t.info = GetTextureFormatInfo(fetch.Format(), AllSigned(fetch));
  t.width = width;
  t.height = height;
  t.depth = depth;
  t.scale = scale;
  // No more levels than the size has (GetMaxMipLevels, 0x826554B8).
  const u32 largest = std::max({width, height, fetch.Dimension() == TextureDimension::Tex3D ? depth : 1u});
  const u32 size_levels = 32 - u32(std::countl_zero(largest));
  // tw2de (2026-12-24, dedicated movie upload image): single_level forces
  // one mip level for a non-render-target child whose fetch describes a
  // mip chain the picture does not have (the movie surface).
  t.mip_levels = single_level || render_target || REXCVAR_GET(tw2de_diag_base_level_only)
                     ? 1
                     : std::min(fetch.MaxMipLevel() + 1, size_levels);
  t.render_target = render_target;
  plume::RenderFormat format = render_target ? rt_format : t.info.host;
  if (format == plume::RenderFormat::UNKNOWN)
    return false;
  // tw2de (2026-12-27, build 614 sign/format audit; build 621 DEFAULT ON,
  // same-APK escape tw2-no-sign-format.txt, restart to toggle;
  // tw2-sign-format.txt is now a no-op). The fetch constant's per-component
  // sign (dword 0 bits 2-9) is applied nowhere except all-Signed plain
  // formats (AllSigned -> SNORM): Gamma/Biased/mixed patterns and every BC
  // format read as UNORM whatever the guest declares (the batch 5a G8 census
  // below logs the patterns). Where a host format carries the declared
  // conversion exactly, use it: Gamma RGB on the BC/8_8_8_8 family as the
  // SRGB variant (same blocks, sampler decodes), signed DXN/DXT5A as
  // BC5/BC4_SNORM (AllSigned can never fire for them: it demands all four
  // components Signed, and these have two/one). Biased and mixed-sign plain
  // formats have no host equivalent and stay UNORM. t.info.host moves with
  // 'format': the upload copy locations are built from it.
  if (!render_target) {
    static const bool sign_format = !TW2_FlagFilePresent("tw2-no-sign-format.txt");
    (void)TW2_FlagFilePresent("tw2-sign-format.txt");  // build 621: legacy opt-in, now a no-op
    if (sign_format) {
      using F = plume::RenderFormat;
      const bool gamma_rgb = fetch.Sign(0) == TextureSign::Gamma &&
                             fetch.Sign(1) == TextureSign::Gamma &&
                             fetch.Sign(2) == TextureSign::Gamma;
      F signed_format = format;
      // plume has no SRGB RenderFormat variants (614 compile proved it):
      // Gamma stays UNORM here; only signed DXN/DXT5A map below.
      (void)gamma_rgb;
      if (fetch.Format() == GpuTextureFormat::FmtDXN &&
                 fetch.Sign(0) == TextureSign::Signed &&
                 fetch.Sign(1) == TextureSign::Signed) {
        signed_format = F::BC5_SNORM;
      } else if (fetch.Format() == GpuTextureFormat::FmtDXT5A &&
                 fetch.Sign(0) == TextureSign::Signed) {
        signed_format = F::BC4_SNORM;
      }
      if (signed_format != format) {
        static std::atomic<unsigned> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
          char line[200];
          std::snprintf(line, sizeof(line),
                        "[sign-format] guest format %u signs %u%u%u%u %ux%u host %u -> %u",
                        u32(fetch.Format()), u32(fetch.Sign(0)), u32(fetch.Sign(1)),
                        u32(fetch.Sign(2)), u32(fetch.Sign(3)), width, height,
                        u32(format), u32(signed_format));
          TW2_PortLog(line);
        }
        format = signed_format;
        t.info.host = signed_format;
      }
    }
  }
  // tw2de (2026-12-23, batch 5a G7): Fmt32_32_32_Float's 12-byte texel is not a
  // power of two, and the tiled read (ReadLevel/TiledOffset2D) is parameterised by
  // log2 block bytes: a tiled one would be read at 4-byte-block offsets. Linear
  // reads are exact; a tiled one keeps binding the black null, loudly, until its
  // tiling is known.
  if (!render_target && fetch.Format() == GpuTextureFormat::Fmt32_32_32_Float && fetch.Tiled()) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "texture format 57 tiled %ux%u not mapped (12-byte texel tiling unknown; black null)",
                    width, height);
      TW2_PortLog(line);
    }
    return false;
  }
  // tw2de (batch 2a D5, batch 5a G7): proof the newly-mapped formats engage (once
  // per format; 33/34/35 Fmt32, 57 Fmt32_32_32_Float, 58 DXT3A).
  if (!render_target && (u32(fetch.Format()) == 5u || u32(fetch.Format()) == 13u ||
                         u32(fetch.Format()) == 21u || u32(fetch.Format()) == 33u ||
                         u32(fetch.Format()) == 34u || u32(fetch.Format()) == 35u ||
                         u32(fetch.Format()) == 57u || u32(fetch.Format()) == 58u)) {
    static std::atomic<uint64_t> easy_seen{0};
    const uint64_t bit = 1ull << (u32(fetch.Format()) & 63u);
    if (!(easy_seen.fetch_or(bit, std::memory_order_relaxed) & bit)) {
      char line[200];
      std::snprintf(line, sizeof(line), "texture format %u mapped: %ux%u host_format %u (was black null)",
                    u32(fetch.Format()), width, height, u32(format));
      TW2_PortLog(line);
    }
  }
  // tw2de (2026-12-23, batch 5a G8): sign census, once per (format, sign pattern),
  // all-unsigned silent. Only all-Signed affects the host format today; mixed-sign
  // SNORM reads as UNORM and Biased/Gamma are applied nowhere, so whether any of
  // that engages (and a CPU decode is worth building) is what this line answers.
  {
    const uint32_t pattern = u32(fetch.Sign(0)) | u32(fetch.Sign(1)) << 2 |
                             u32(fetch.Sign(2)) << 4 | u32(fetch.Sign(3)) << 6;
    if (pattern) {
      static std::atomic<uint64_t> sign_seen[256] = {};
      static std::atomic<unsigned> sign_said{0};
      const uint32_t key = (u32(fetch.Format()) & 63u) << 8 | pattern;
      const uint64_t bit = 1ull << (key & 63u);
      if (!(sign_seen[key >> 6].fetch_or(bit, std::memory_order_relaxed) & bit) &&
          sign_said.fetch_add(1, std::memory_order_relaxed) < 128) {
        char line[200];
        std::snprintf(line, sizeof(line), "texture sign: format %u signs %u%u%u%u %ux%u%s",
                      u32(fetch.Format()), u32(fetch.Sign(0)), u32(fetch.Sign(1)),
                      u32(fetch.Sign(2)), u32(fetch.Sign(3)), width, height,
                      render_target ? " (resolve dest)" : "");
        TW2_PortLog(line);
      }
    }
  }
  // work764 census (log-only, default on, escape tw2-no-packedfmt-census.txt):
  // guest packed textures (1_5_5_5=3, 5_6_5=4, 2_10_10_10=7, 4_4_4_4=15,
  // 2_10_10_10_As16=54) expand 2x on Vulkan (NativeFormats() deko3d-only,
  // format.cpp): host bytes below are level-0 area x host B/px, native is
  // half. Creations only (cache misses); bind frequency is not counted.
  // Signed packed stays expanded even natively, so it is split out.
  {
    static const bool pk_off = TW2_FlagFilePresent("tw2-no-packedfmt-census.txt");
    const uint32_t gf = uint32_t(fetch.Format());
    if (!pk_off && (gf == 3 || gf == 4 || gf == 7 || gf == 15 || gf == 54)) {
      struct PkTex {
        uint64_t creates = 0, rt = 0, signed_ = 0, mips = 0, area = 0, host_bytes = 0;
        uint64_t by_fmt[5] = {};
      };
      static PkTex pk;
      if (pk.creates == 0)
        TW2_PortLog("[packed764] ON textures (escape tw2-no-packedfmt-census.txt)");
      const uint64_t layers = t.dimension == TextureDimension::Cube ? 6 : (depth ? depth : 1);
      const uint64_t area = uint64_t(width) * height * layers;
      const uint64_t host_bpp = (gf == 7 || gf == 54) ? 8 : 4;
      ++pk.creates;
      if (render_target) ++pk.rt;
      if (AllSigned(fetch)) ++pk.signed_;
      if (t.mip_levels > 1) ++pk.mips;
      pk.area += area;
      pk.host_bytes += area * host_bpp;
      pk.by_fmt[gf == 3 ? 0 : gf == 4 ? 1 : gf == 7 ? 2 : gf == 15 ? 3 : 4]++;
      if (pk.creates <= 32 || pk.creates % 128 == 0) {
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[packed764] tex creates %llu rt %llu signed %llu mips %llu area %llu hostMB %.2f "
                      "byFmt 3:%llu 4:%llu 7:%llu 15:%llu 54:%llu last gf %u %ux%u rt %d hostFmt %u",
                      (unsigned long long)pk.creates, (unsigned long long)pk.rt,
                      (unsigned long long)pk.signed_, (unsigned long long)pk.mips,
                      (unsigned long long)pk.area, double(pk.host_bytes) / 1e6,
                      (unsigned long long)pk.by_fmt[0], (unsigned long long)pk.by_fmt[1],
                      (unsigned long long)pk.by_fmt[2], (unsigned long long)pk.by_fmt[3],
                      (unsigned long long)pk.by_fmt[4], gf, width, height,
                      render_target ? 1 : 0, uint32_t(format));
        TW2_PortLog(line);
      }
    }
  }
  // tw2de (2026-10-25, tw2de_deko3d_native_formats): the first texture of each packed format, once (whether the
  // game uses them, and where to look if one shows wrong colours).
  {
    using F = plume::RenderFormat;
    static std::atomic<uint32_t> seen{0};
    const uint32_t bit = format == F::R10G10B10A2_UNORM ? 1u : format == F::R5G6B5_UNORM ? 2u
                         : format == F::R5G5B5A1_UNORM ? 4u : format == F::R4G4B4A4_UNORM ? 8u : 0u;
    if (bit && !(seen.fetch_or(bit, std::memory_order_relaxed) & bit)) {
      static const char *const kNames[] = {"", "10:10:10:2", "5:6:5", "", "1:5:5:5", "", "", "", "4:4:4:4"};
      RGPU_INFO("[textures] first {} texture in the GPU's own format: {}x{}, guest format {}{} (tw2de_deko3d_native_formats)",
                kNames[bit], width, height, u32(fetch.Format()), render_target ? ", a resolve destination" : "");
    }
  }

  plume::RenderDevice *device = Video::Device();
  plume::RenderTextureDesc desc;
  plume::RenderTextureViewDesc view_desc;
  const uint32_t bs = render_target ? 1 : t.info.block_size;
  const uint32_t w = scale.Size((t.width + bs - 1) / bs * bs);
  const uint32_t h = scale.Size((t.height + bs - 1) / bs * bs);
  t.extra_levels = 0;
  if (render_target && host_levels && t.dimension == TextureDimension::Tex2D &&
      State().texture_mip_ps) {
    // No more than the host size has.
    const uint32_t host_levels_max = 32 - uint32_t(std::countl_zero(std::max(w, h)));
    t.extra_levels = std::min(ExtraLevels(scale), host_levels_max - 1);
    t.mip_levels += t.extra_levels;
  }
  t.stacked = fetch.Dimension() == TextureDimension::Tex2D && fetch.Stacked();
  switch (t.dimension) {
  case TextureDimension::Tex3D:
    if (t.stacked) {
      // Viewed as a 2D array, which takes two layers at least (StackedLayers).
      desc = plume::RenderTextureDesc::Texture(plume::RenderTextureDimension::TEXTURE_2D, w, h, 1,
                                               t.mip_levels, StackedLayers(t), format);
      view_desc = plume::RenderTextureViewDesc::Texture2D(format);
    } else {
      desc = plume::RenderTextureDesc::Texture3D(w, h, t.depth, t.mip_levels, format);
      view_desc = plume::RenderTextureViewDesc::Texture3D(format);
    }
    break;
  case TextureDimension::Cube:
    desc = plume::RenderTextureDesc::Texture(plume::RenderTextureDimension::TEXTURE_2D, w, h, 1,
                                             t.mip_levels, 6, format,
                                             plume::RenderTextureFlag::CUBE);
    view_desc = plume::RenderTextureViewDesc::TextureCube(format);
    t.depth = 6;
    break;
  default:
    desc = plume::RenderTextureDesc::Texture2D(w, h, t.mip_levels, format);
    view_desc = plume::RenderTextureViewDesc::Texture2D(format);
    t.depth = 1;
    break;
  }
  if (render_target)
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  // tw2de (2026-10-20): whether the game uses stacked (2D array) or volume textures at all, once each (SASRT's
  // deko3d findings: plume's 2D view of a 2D array, and 3D images; docs/deko3d-port-faq.md).
  if (t.dimension == TextureDimension::Tex3D) {
    static std::atomic<bool> logged_stacked{false}, logged_volume{false};
    std::atomic<bool> &logged = t.stacked ? logged_stacked : logged_volume;
    if (!logged.exchange(true, std::memory_order_relaxed))
      RGPU_INFO("[textures] first {} texture: {}x{}x{}, {} levels, host format {}",
                t.stacked ? "stacked (2D array)" : "volume (3D)", w, h, t.depth, t.mip_levels, int(format));
  }
  t.host_format = format;
  t.alloc_width = w;
  t.alloc_height = h;
  // Beyond what the backends create (plume returns an object without a
  // resource then); Xenos textures are at most 8192 wide/high, and the
  // backends' limit is 16384.
  const uint32_t max_size = scale.Factor() > 1.0f ? kMaxTextureSize * 2 : kMaxTextureSize;
  if (w > max_size || h > max_size || t.depth > kMaxTextureSize)
    return false;
  t.texture = device->createTexture(desc);
  if (!TextureCreated(t.texture.get())) {
    t.texture.reset();
    ReportDeviceLost(device);
    return false;
  }
  t.texture->setName("renut texture");

  view_desc.mipLevels = t.mip_levels;
  view_desc.componentMapping = SwizzleMapping(fetch.Swizzle(), swap_red_blue, format);
  t.view_desc = view_desc;
  t.view_swizzle = fetch.Swizzle();
  t.view_swap_red_blue = swap_red_blue;
  t.view = t.texture->createTextureView(view_desc);
  if (!t.view)
    return false;
  t.layout = plume::RenderTextureLayout::UNKNOWN;
  t.slot = Video::AllocateTextureSlotLocked();
  if (t.slot == kInvalidDescriptor)
    return false;
  Video::SetTextureSlotLocked(t.slot, t.texture.get(), t.view.get(), HeapForTexture(t));
  return true;
}

void MaskedDesc(const TextureFetch &fetch, u32 out[6]) {
  for (int i = 0; i < 6; ++i)
    out[i] = fetch.dword[i] & kDescMask[i];
}

void Retire(HostTexture &t) {
  ++g_texture_epoch;  // tw2de (CPU proposal 2)
  DepthHandOverForgetLocked(t);  // tw2de (2026-10-19, tw2de_deko3d_depth_handover)
  if (t.slot != UINT32_MAX && t.slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(t.slot);
  t.slot = UINT32_MAX;
  for (HostTexture::SwizzleView &v : t.swizzle_views) {
    Video::FreeTextureSlotLocked(v.slot);
    Video::RetireLocked(std::move(v.view));
  }
  t.swizzle_views.clear();
  if (t.level0_slot != UINT32_MAX && t.level0_slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(t.level0_slot);
  t.level0_slot = UINT32_MAX;
  Video::RetireLocked(std::move(t.level0_view));
  Video::RetireLocked(std::move(t.copy_framebuffer));  // tw2de (2026-10-18)
  for (HostTexture::SliceTarget &st : t.slice_targets) {  // tw2de (2026-11-12)
    Video::RetireLocked(std::move(st.framebuffer));
    Video::RetireLocked(std::move(st.view));
  }
  t.slice_targets.clear();
  if (t.mips_pending_set) {  // tw2de (2026-11-08, tw2de_lazy_resolve_mips)
    t.mips_pending_set = false;
    --g_mips_pending;
  }
  for (HostTexture::MipTarget &m : t.mip_targets) {  // tw2de (2026-11-08)
    if (m.slot != UINT32_MAX && m.slot != kInvalidDescriptor)
      Video::FreeTextureSlotLocked(m.slot);
    Video::RetireLocked(std::move(m.framebuffer));
    Video::RetireLocked(std::move(m.view));
  }
  t.mip_targets.clear();
  Video::RetireLocked(std::move(t.view));
  Video::RetireLocked(std::move(t.texture));
  if (t.gen_mips)  // build 636: the sidecar goes with its owner
    RetireGenMipsLocked(t);
  if (t.movie_upload) {  // tw2de (2026-12-24): the dedicated child goes with its owner
    Retire(*t.movie_upload);
    t.movie_upload.reset();
  }
  if (t.words) {
    for (HostTexture::WordsView &v : t.words_views) {  // tw2de (tw2de_gpu_depth_words_view)
      if (v.slot != UINT32_MAX && v.slot != kInvalidDescriptor)
        Video::FreeTextureSlotLocked(v.slot);
      Video::RetireLocked(std::move(v.view));
    }
    t.words_views.clear();
    Video::RetireLocked(std::move(t.depth_framebuffer));
    Retire(*t.words);
    t.words.reset();
    std::erase_if(g_depth_words, [&t](const auto &entry) { return entry.second == &t; });
  }
  if (t.render_target)
    std::erase_if(g_resolve_targets, [&t](const auto &entry) { return entry.second == &t; });
}

// Two descriptions of the same data: the same memory, format, endianness, size
// and dimension (fetch dwords 1, 2 and the dimension in 5). Fetch constants of
// the same memory may still differ in pitch, swizzle or mip fields.
bool SameData(const u32 a[6], const u32 b[6]) {
  constexpr u32 kDimensionMask = 0x600u;  // fetch dword 5 bits 9-10
  return a[1] == b[1] && a[2] == b[2] && (a[5] & kDimensionMask) == (b[5] & kDimensionMask);
}

// The resolve destination another header wrote this texture's memory through,
// when it holds the same data (SameData). Only the GPU has what the resolve
// wrote.
HostTexture *ResolvedAlias(u32 texture_va, const TextureFetch &fetch, const u32 desc[6]) {
  auto it = g_resolve_targets.find(fetch.BasePage());
  if (it == g_resolve_targets.end())
    return nullptr;
  HostTexture *resolved = it->second;
  if (resolved->guest_va == texture_va || !resolved->texture)
    return nullptr;
  // tw2de (2026-12-28, build 631: stale normals): on the console a render target lives in EDRAM and a shader samples
  // it in place, so the guest never has to resolve before reading it. The port has no EDRAM, so the alias above
  // serves the resolve destination - and that only refreshes when the guest explicitly resolves. When the sampled
  // address is itself a render target, the guest is asking for the surface being drawn into right now, not for the
  // last resolve of it: decline the destination and let the caller's own-image path bind the target. The condition
  // is the address being a live host surface, not the destination's age: a fresh destination can still be a frame
  // behind, and a surface that is not a target keeps being served as before.
  // Build 638 regression fix: declining here does NOT bind the own
  // surface image -- no such path exists in the caller, which falls
  // through to a guest-memory upload of bytes no resolve ever wrote
  // (zero/stale normals, hash-cached). That is the 634-worse-than-628
  // mechanism. Default is the 628 behaviour (serve the resolve
  // destination); the decline is opt-in only until a real own-image
  // bind exists. Opt in: tw2-alias-decline-own-rt.txt.
  static const bool alias_decline_opt_in =
      TW2_FlagFilePresent("tw2-alias-decline-own-rt.txt");
  if (alias_decline_opt_in) {
   if (const HostSurface *own = GetHostSurfaceLocked(texture_va); own && !own->depth) {
    static std::atomic<unsigned> said{0};
    const unsigned n = said.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 16 || n % 600 == 0) {
      char line[240];
      std::snprintf(line, sizeof(line),
                    "texture alias declined: va %08X is a live render target, resolve destination %08X "
                    "written_frame %llu frame %llu (own image follows) (#%u)",
                    texture_va, resolved->guest_va,
                    static_cast<unsigned long long>(resolved->written_frame),
                    static_cast<unsigned long long>(g_frame), n);
      TW2_PortLog(line);
    }
    return nullptr;
   }
  }
  if (!SameData(resolved->desc, desc)) {
    // tw2de (2026-12-26, black gameplay): SameData demands the exact guest
    // format, endian and size dword. A deferred pass that samples a resolve
    // destination through another view of the same memory (the 10-bit /
    // As16_16_16_16 family, a different endian, a size dword that encodes
    // the same texel size differently) therefore fell through to a
    // guest-memory upload --
    // memory no resolve ever writes, i.e. black diffuse under live lights
    // and HUD (the Xenia #742 shape). The host image holds numeric texel
    // values, not guest bit patterns, so a same-size colour view of a
    // destination resolved within the last few frames samples the same
    // picture. Depth destinations keep their own words path, and the
    // recency gate keeps a reused page from aliasing a stale resolve.
    u32 width = 0, height = 0, depth = 0;
    fetch.Size(width, height, depth);
    const bool colour_view =
        fetch.Format() != GpuTextureFormat::Fmt24_8 &&
        fetch.Format() != GpuTextureFormat::Fmt24_8_Float &&
        resolved->guest_format != GpuTextureFormat::Fmt24_8 &&
        resolved->guest_format != GpuTextureFormat::Fmt24_8_Float && !resolved->words;
    const bool recent = resolved->gpu_written && resolved->written_frame != 0 &&
                        g_frame >= resolved->written_frame &&
                        g_frame - resolved->written_frame <= 3;
    // Build 654 (alias refresh): a destination resolved once or twice
    // and then sampled for the rest of the run is intentionally old
    // (intro-film surface class, static probe/lightmap), not a stale
    // producer. Refusing it serves guest memory no resolve ever wrote
    // (zeros/checker) -- worse than the held picture. Refresh-serve it
    // through this widened view too; the guest-write invalidation in
    // BindTextureLocked still drops it if guest bytes move. A
    // frequently-resolved destination gone quiet keeps the recency
    // refusal. Escape tw2-no-alias-refresh.txt restores 652/653.
    static const bool no_alias_refresh_w =
        TW2_FlagFilePresent("tw2-no-alias-refresh.txt");
    const bool refresh_old = !no_alias_refresh_w && resolved->gpu_written &&
                             resolved->written_frame != 0 && resolved->resolves <= 2;
    const bool recent_or_refresh = recent || refresh_old;
    // tw2de (2026-12-26, alpha/alias audit): tighten the widening before it
    // ships. Same page + same size alone lets a same-size different-bpp
    // view (16bpp/BC over a reused page) hijack the resolve image, and a
    // stacked view is a different layout entirely. Require equal
    // bits-per-pixel (the 10-bit/As16 family the deferred chain uses is
    // 32bpp on both sides), no stacking, and a pitch that fits the width.
    const bool same_bpp = FormatBitsPerPixel(fetch.Format()) != 0 &&
                          FormatBitsPerPixel(fetch.Format()) ==
                              FormatBitsPerPixel(resolved->guest_format);
    const bool pitch_sane = fetch.PitchTexels() == 0 ||
                            (fetch.PitchTexels() >= width && fetch.PitchTexels() < width + 64);
    if (!colour_view || !recent_or_refresh || !same_bpp || !pitch_sane || fetch.Stacked() ||
        resolved->dimension != HostDimension(fetch) || resolved->width != width ||
        resolved->height != height) {
      // A SameData miss over a resolve page was silent before (guest-zero
      // upload, warning off the exported log). Name it, capped, so one run
      // proves or kills the alias-miss theory either way.
      // tw2de (2026-12-26, build 608): the cap was 16, all spent in menu
      // frames, so build 607's log cannot say whether the fmt6-over-depth
      // miss persists into gameplay (the dark-blue co-cause candidate).
      // First 64, then every 600th, with the running count in the line.
      static std::atomic<unsigned> miss_said{0};
      const unsigned miss_n = miss_said.fetch_add(1, std::memory_order_relaxed) + 1;
      if (miss_n <= 64 || miss_n % 600 == 0) {
        char line[380];
        std::snprintf(line, sizeof(line),
                      "texture alias miss: va %08X fmt %u %ux%u pitch %u stacked %d over resolve destination "
                      "%08X fmt %u %ux%u gpu_written %d written_frame %llu frame %llu (guest upload follows) "
                      "(#%u)",
                      texture_va, u32(fetch.Format()), width, height, fetch.PitchTexels(),
                      int(fetch.Stacked()), resolved->guest_va, u32(resolved->guest_format),
                      resolved->width, resolved->height, int(resolved->gpu_written),
                      static_cast<unsigned long long>(resolved->written_frame),
                      static_cast<unsigned long long>(g_frame), miss_n);
        TW2_PortLog(line);
      }
      return nullptr;
    }
    static std::atomic<unsigned> widened_said{0};
    if (widened_said.fetch_add(1, std::memory_order_relaxed) < 16) {
      char line[320];
      std::snprintf(line, sizeof(line),
                    "texture alias widened: va %08X fmt %u %ux%u samples resolve destination %08X "
                    "fmt %u %ux%u written_frame %llu frame %llu (format/endian/size not in identity)",
                    texture_va, u32(fetch.Format()), width, height, resolved->guest_va,
                    u32(resolved->guest_format), resolved->width, resolved->height,
                    static_cast<unsigned long long>(resolved->written_frame),
                    static_cast<unsigned long long>(g_frame));
      TW2_PortLog(line);
    }
    return resolved;
  }
  // Batch 6 G10 (log only): SameData matches base page + format + dimension,
  // not pitch/sign/swizzle/exp/mip - a bind differing there samples the
  // destination under the destination's own layout. Name it, capped; the
  // identity is not widened here.
  if (resolved->desc[0] != desc[0] || resolved->desc[3] != desc[3] ||
      resolved->desc[4] != desc[4] || (resolved->desc[5] & 0x3FFu) != (desc[5] & 0x3FFu)) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
      char line[320];
      std::snprintf(line, sizeof(line),
                    "texture alias layout differs: va %08X resolved %08X desc %08X %08X %08X %08X "
                    "vs %08X %08X %08X %08X (pitch/sign/swizzle/exp/mip not in alias identity)",
                    texture_va, resolved->guest_va, desc[0], desc[3], desc[4], desc[5],
                    resolved->desc[0], resolved->desc[3], resolved->desc[4], resolved->desc[5]);
      TW2_PortLog(line);
    }
  }
  // Build 653 (checker squares): ResolveTarget registers the
  // destination in g_resolve_targets before any copy lands
  // (gpu_written/written_frame still 0, image discarded), and the
  // SameData path served it anyway -- recency below exempted
  // written_frame == 0, so a never-written producer destination
  // (AO/shadow/depth band) sampled as uninitialised checker until
  // its first resolve, and forever if that resolve kept failing.
  // The widened path already required gpu_written + recent; make
  // SameData require gpu_written too. Movie surface exempt (its
  // alias branch byte-verifies guest picture vs resolve content;
  // refusing there is the 634 shape). Escape
  // tw2-no-alias-recency.txt restores 652 serving.
  {
    static const bool alias_recency_653 = !TW2_FlagFilePresent("tw2-no-alias-recency.txt");
    const uint32_t movie_va_653 = tw2de::renut_gpu::EmptyMovieTexture();
    const bool movie_surface_653 =
        resolved->movie ||
        (movie_va_653 != 0 && (texture_va == movie_va_653 || resolved->guest_va == movie_va_653));
    if (alias_recency_653 && !movie_surface_653 && !resolved->gpu_written) {
      static std::unordered_map<uint64_t, uint32_t> unwritten_seen;
      const uint64_t key = (uint64_t(texture_va) << 32) | resolved->guest_va;
      if (unwritten_seen.size() < 256 && unwritten_seen.emplace(key, 1).second) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[alias-unwritten] va %08X fmt %u not served destination %08X fmt %u "
                      "%ux%u resolves %llu written_frame %llu frame %llu (guest upload follows)",
                      texture_va, u32(fetch.Format()), resolved->guest_va,
                      u32(resolved->guest_format), resolved->width, resolved->height,
                      (unsigned long long)resolved->resolves,
                      (unsigned long long)resolved->written_frame,
                      (unsigned long long)g_frame);
        TW2_PortLog(line);
      }
      return nullptr;
    }
  }
  // Instinct 635 (alias recency fix, escape tw2-no-alias-recency.txt):
  // a destination written more than 3 frames ago (the same "current"
  // definition the descriptor-mismatch widening above uses) is not
  // served; the caller falls through to the guest upload. Shipped with
  // the [alias-hit] line below so one log shows every refusal's cost.
  // Movie guard: the resolve-once movie surface (44CE21E0 class,
  // written frame 2, read all run in the 628 log) is exempt by
  // identity -- resolved->movie or the named empty-movie VA -- so the
  // intro movie keeps its destination; other resolve-once surfaces
  // are not exempt and remain the stated regression risk.
  static const bool alias_recency = !TW2_FlagFilePresent("tw2-no-alias-recency.txt");
  const uint32_t movie_va = tw2de::renut_gpu::EmptyMovieTexture();
  const bool movie_surface = resolved->movie || (movie_va != 0 && (texture_va == movie_va ||
                                                                    resolved->guest_va == movie_va));
  if (alias_recency && !movie_surface && resolved->written_frame &&
      g_frame > resolved->written_frame + 3) {
    // Build 654 (alias refresh, Instinct priority): 652's blunt age
    // refusal makes intentionally-old destinations collateral -- the
    // intro-film surface is written once (frame 2 class) and read all
    // run, and identity exemption only helps when movie/EmptyMovie VA
    // naming lands on this object. A destination with <=2 resolves
    // ever is resolve-once by construction: refresh-serve its held
    // picture instead of falling through to a guest upload of bytes
    // no resolve wrote (the checker/black shape). Safety: the
    // guest-write invalidation downstream (ExtentClean store cards)
    // still drops this alias the frame guest bytes move, and a
    // destination that resolved often then went quiet (>2 resolves,
    // the stale-producer/Geralt-material shape recency was built
    // for) is still refused below. Escape
    // tw2-no-alias-refresh.txt restores the blunt 652/653 refusal;
    // tw2-no-alias-recency.txt still disables recency whole.
    static const bool no_alias_refresh =
        TW2_FlagFilePresent("tw2-no-alias-refresh.txt");
    if (!no_alias_refresh && resolved->gpu_written && resolved->resolves <= 2) {
      static std::unordered_map<uint64_t, uint32_t> refresh_seen;
      const uint64_t key = (uint64_t(texture_va) << 32) | resolved->guest_va;
      if (refresh_seen.size() < 256 && refresh_seen.emplace(key, 1).second) {
        char line[288];
        std::snprintf(line, sizeof(line),
                      "[alias-refresh] va %08X served intentionally-old destination %08X "
                      "fmt %u %ux%u resolves %llu written_frame %llu frame %llu age %llu "
                      "(guest-write invalidation still armed; escape "
                      "tw2-no-alias-refresh.txt)",
                      texture_va, resolved->guest_va, u32(resolved->guest_format),
                      resolved->width, resolved->height,
                      (unsigned long long)resolved->resolves,
                      (unsigned long long)resolved->written_frame,
                      (unsigned long long)g_frame,
                      (unsigned long long)(g_frame - resolved->written_frame));
        TW2_PortLog(line);
      }
      return resolved;
    }
    static std::atomic<unsigned> stale_said{0};
    const unsigned n = stale_said.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32 || n % 600 == 0) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "texture alias stale: va %08X not served destination %08X written_frame %llu "
                    "frame %llu (served the address instead) (#%u)",
                    texture_va, resolved->guest_va,
                    static_cast<unsigned long long>(resolved->written_frame),
                    static_cast<unsigned long long>(g_frame), n);
      TW2_PortLog(line);
    }
    return nullptr;
  }
  return resolved;
}

// tw2de: the resolve destinations a larger 2D texture lies over, each a band of its rows (tiled memory: the rows
// of a texture of the same pitch at a later address are its rows further down). The game resolves its shadow cascades
// into 1024x1024 destinations one after another and samples them as one 1024x2048 texture (24_8, and its 8_8_8_8
// view of the words); renut made that texture from guest memory, which no resolve writes: the shadow test saw
// garbage, the world went black.
struct CompositePart {
  HostTexture *dest = nullptr;  // the resolve destination
  u32 y = 0;                    // its first row in the texture (guest rows)
  bool words = false;           // its depth words (an 8_8_8_8 texture over a depth resolve)
};

uint32_t ResolveComposite(u32 texture_va, const TextureFetch &fetch, CompositePart *parts, uint32_t max_parts) {
  if (g_resolve_targets.empty() || !fetch.Tiled() || fetch.Stacked() || fetch.Dimension() != TextureDimension::Tex2D)
    return 0;
  const GpuTextureFormat format = fetch.Format();
  const bool words_fetch = format == GpuTextureFormat::Fmt8_8_8_8;
  if (FormatBitsPerPixel(format) != 32)
    return 0;
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  const u32 pitch = fetch.PitchTexels() ? fetch.PitchTexels() : (width + 31) & ~31u;
  const u64 row_bytes = u64(pitch) * 4;
  const u32 base = fetch.BasePage();
  const u64 end = u64(base) * 4096 + row_bytes * height;
  uint32_t count = 0;
  for (const auto &[page, dest] : g_resolve_targets) {
    // Build 653: a part whose destination was registered but never
    // resolved into holds a discarded image; copying it printed a
    // checker band over the guest upload. Skip it this bind (the
    // composite is re-evaluated every bind, so it joins once written).
    if (!dest || !dest->texture || !dest->gpu_written || dest->guest_va == texture_va ||
        page < base || u64(page) * 4096 >= end)
      continue;
    if (dest->dimension != TextureDimension::Tex2D || dest->stacked || dest->width != width)
      continue;
    const u64 offset = u64(page - base) * 4096;
    if (offset % (row_bytes * 32))
      continue;
    const u32 y = u32(offset / row_bytes);
    if (y + dest->height > height || (y == 0 && dest->height == height))
      continue;  // the same size at the same place: ResolvedAlias / DepthWordsSource
    const bool depth_dest = dest->words != nullptr;
    bool words = false;
    if (depth_dest && words_fetch)
      words = true;
    else if (dest->guest_format != format)
      continue;
    if (count < max_parts)
      parts[count++] = CompositePart{dest, y, words};
  }
  return count;
}

// tw2de (2026-11-05, seen18): the parts cover every row of 't' (one level, no slices): nothing of the guest data
// would be left after CopyCompositeLocked.
bool CompositeCoversAll(const TextureFetch &fetch, const HostTexture &t, const CompositePart *parts, uint32_t count) {
  if (t.extra_levels != 0 || t.depth > 1 || count == 0)
    return false;
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  std::pair<u32, u32> rows[8];
  const uint32_t n = std::min<uint32_t>(count, 8);
  for (uint32_t i = 0; i < n; ++i)
    rows[i] = {parts[i].y, parts[i].y + parts[i].dest->height};
  std::sort(rows, rows + n);
  u32 covered = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (rows[i].first > covered)
      return false;  // a gap
    covered = std::max(covered, rows[i].second);
  }
  return covered >= height;
}

// Copies the parts' content into 't' when one has resolved since (or once a frame). Returns how
// many parts were copied (batch 2a D2: the caller gates upload suppression on all of them landing).
uint32_t CopyCompositeLocked(HostTexture &t, CompositePart *parts, uint32_t count) {
  uint64_t key = g_frame * 0x9E3779B97F4A7C15ull;
  for (uint32_t i = 0; i < count; ++i)
    key += parts[i].dest->resolves * (i + 1) + uintptr_t(parts[i].dest);
  if (t.composite_copied == key)
    return t.composite_last_copied;
  // tw2de (2026-11-08): a depth resolve left in its target's image (the depth hand-over) is drawn into its texture
  // first: the copy read the texture, which never had it. The shadow cascades' 1024x2048 24_8 texture was all 1.0
  // (far): no real-time shadows (characters, monsters) anywhere. (The words path draws it in EnsureDepthWordsLocked.)
  int made[8] = {};
  for (uint32_t i = 0; i < count; ++i)
    if (!parts[i].words)
      made[i & 7] = DepthHandOverMaterialiseLocked(*parts[i].dest);
  // tw2de (2026-11-08, shadows diagnostic): each part as found (tw2de_diag_log, 48 lines).
  static uint32_t parts_logged = 0;
  if (REXCVAR_GET(tw2de_diag_log) && parts_logged < 48)
    for (uint32_t i = 0; i < count && parts_logged < 48; ++i, ++parts_logged) {
      const HostTexture &d = *parts[i].dest;
      RGPU_INFO("[composite] frame {}: texture {:08X} {}x{} (format {} host {} scale {}) part {} of {}: {:08X} {}x{} at "
                "row {} (host {} scale {} words {} resolves {} gpu_written {}), hand-over {}",
                g_frame, t.guest_va, t.width, t.height, u32(t.guest_format), u32(t.host_format), t.scale.code, i, count,
                d.guest_va, d.width, d.height, parts[i].y, u32(d.host_format), d.scale.code, parts[i].words, d.resolves,
                d.gpu_written, made[i & 7]);
    }
  plume::RenderCommandList *cmd = State().command_list;
  if (!cmd) {
    t.composite_last_copied = 0;
    t.composite_incomplete = count != 0;
    return 0;
  }
  uint32_t copied = 0;
  for (uint32_t i = 0; i < count; ++i) {
    HostTexture &d = *parts[i].dest;
    HostTexture *source = &d;
    if (parts[i].words) {
      EnsureDepthWordsLocked(d);
      source = d.words.get();
    }
    if (!source || !source->texture || source->host_format != t.host_format || source->scale != t.scale) {
      // tw2de (batch 2a D2): unconditional (capped) - a skipped part with the upload suppressed was
      // a permanently black texture with only a diag-gated line to show for it.
      {
        static std::atomic<unsigned> skip_said{0};
        if (skip_said.fetch_add(1, std::memory_order_relaxed) < 16) {
          char line[300];
          std::snprintf(line, sizeof(line),
                        "composite part skipped: texture %08X part %08X row %u host_format %u vs %u scale %u vs %u "
                        "(guest upload not suppressed)",
                        t.guest_va, d.guest_va, parts[i].y, source ? u32(source->host_format) : 0u,
                        u32(t.host_format), source ? source->scale.code : 0u, t.scale.code);
          TW2_PortLog(line);
        }
      }
      static uint32_t why_logged = 0;
      if (REXCVAR_GET(tw2de_diag_log) && why_logged++ < 24)
        RGPU_INFO("[tw2de] texture {:08X}: resolve destination {:08X} at row {} not copied: {} (format {} vs {}, "
                  "scale {} vs {}, {}x{}, {} resolves)",
                  t.guest_va, d.guest_va, parts[i].y,
                  !source ? "no words" : !source->texture ? "no texture" : "other format or scale",
                  source ? u32(source->host_format) : 0, u32(t.host_format), source ? source->scale.code : 0,
                  t.scale.code, d.width, d.height, d.resolves);
      continue;
    }
    TransitionTextureLocked(source, plume::RenderTextureLayout::COPY_SOURCE);
    TransitionTextureLocked(&t, plume::RenderTextureLayout::COPY_DEST);
    // tw2de (2026-11-07, dynamic resolution): the part drawn (Coord; the whole without it) to where it is drawn.
    const plume::RenderBox box(0, 0, int32_t(t.scale.DrawnSize(d.width)), int32_t(t.scale.DrawnSize(d.height)));
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(t.texture.get(), 0, 0),
                           plume::RenderTextureCopyLocation::Subresource(source->texture.get()), 0,
                           u32(t.scale.Coord(int32_t(parts[i].y))), 0, &box);
    t.drs_code = d.drs_code;  // tw2de (2026-11-07, dynamic resolution)
    ++copied;
  }
  t.composite_copied = key;
  t.composite_last_copied = copied;
  t.composite_incomplete = copied < count;
  t.resolve_signature = 0;
  ++g_texture_epoch;
  static uint32_t logged = 0;
  if (REXCVAR_GET(tw2de_diag_log) && logged++ < 40)
    RGPU_INFO("[tw2de] texture {:08X} ({}x{} format {}) put together from {} of {} resolve destinations (frame {})",
              t.guest_va, t.width, t.height, u32(t.guest_format), copied, count, g_frame);
  return copied;
}

// The depth resolve whose words a texture described by 'fetch' reads: a
// 32-bit 8_8_8_8 texture over a depth resolve destination's memory, of its
// size.
HostTexture *DepthWordsSource(const TextureFetch &fetch) {
  if (fetch.Format() != GpuTextureFormat::Fmt8_8_8_8 || g_depth_words.empty())
    return nullptr;
  auto it = g_depth_words.find(fetch.BasePage());
  if (it == g_depth_words.end())
    return nullptr;
  HostTexture *source = it->second;
  u32 width, height, depth;
  fetch.Size(width, height, depth);
  if (!source->words || source->width != width || source->height != height)
    return nullptr;
  return source;
}

// tw2de (tw2de_gpu_depth_words_view, package 28): the slot of a view of the depth resolve's words that 't' (a
// texture over its memory) samples instead of its own copy, or UINT32_MAX (then the copy). The copy is of the whole
// words texture into a texture of the same format, size and one level, made at the first bind after each resolve, and
// every draw binds its textures again: the draws after a resolve read its words either way. So only a texture of that
// format, size and one level, sampled through its own view's description with the fetch's swizzle.
uint32_t WordsViewSlot(HostTexture &t, HostTexture &source, u32 swizzle) {
  if (!tw2de::renut_gpu::DepthWordsViewOn() || !source.words || !source.words->texture ||
      t.host_format != kDepthResolveWordsFormat || t.dimension != TextureDimension::Tex2D || t.stacked ||
      t.mip_levels != 1 || t.alloc_width != source.words->alloc_width || t.alloc_height != source.words->alloc_height)
    return UINT32_MAX;
  for (const HostTexture::WordsView &v : source.words_views) {
    if (v.swizzle == swizzle)
      return v.slot;
  }
  plume::RenderTextureViewDesc desc = t.view_desc;
  desc.mipLevels = 1;
  desc.componentMapping = SwizzleMapping(swizzle, t.view_swap_red_blue, t.host_format);
  HostTexture::WordsView v;
  v.swizzle = swizzle;
  v.view = source.words->texture->createTextureView(desc);
  if (!v.view)
    return UINT32_MAX;
  v.slot = Video::AllocateTextureSlotLocked();
  if (v.slot == kInvalidDescriptor) {
    Video::RetireLocked(std::move(v.view));
    return UINT32_MAX;
  }
  Video::SetTextureSlotLocked(v.slot, source.words->texture.get(), v.view.get());
  ++g_texture_epoch;  // tw2de (CPU proposal 2): a new view
  source.words_views.push_back(std::move(v));
  return source.words_views.back().slot;
}

// Copies the depth resolve's words into 't' (of the source's scale) when it
// has resolved again.
void CopyDepthWords(HostTexture &t, HostTexture &source) {
  if (t.copied_resolve == source.resolves)
    return;
  ++g_texture_epoch;  // tw2de (CPU proposal 2)
  plume::RenderCommandList *cmd = State().command_list;
  TransitionTextureLocked(source.words.get(), plume::RenderTextureLayout::COPY_SOURCE);
  TransitionTextureLocked(&t, plume::RenderTextureLayout::COPY_DEST);
  const plume::RenderBox box(0, 0, int32_t(t.scale.Size(t.width)), int32_t(t.scale.Size(t.height)));
  t.resolve_signature = 0;  // tw2de (tw2de_renut_resolve_skip)
  cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(t.texture.get(), 0, 0),
                         plume::RenderTextureCopyLocation::Subresource(source.words->texture.get()),
                         0, 0, 0, &box);
  t.copied_resolve = source.resolves;
  t.drs_code = source.drs_code;  // tw2de (2026-11-07, dynamic resolution)
  t.uploaded = true;
  RecomputeEmptyUpload(t);
}

// Whether a colour resolve destination holds red and blue exchanged (see Create's swap_red_blue), by
// tw2de_resolve_swap_by_swizzle: 1 FF XIII's rule (the fetch swizzle's X is not X); 0 never; 2 as 1 but not swizzle
// 60A; 3 as 1 and every 16_16_16_16; 4 as 2 and every 16_16_16_16.
static bool ResolveSwapsRedBlue(const TextureFetch &fetch) {
  const int32_t mode = REXCVAR_GET(tw2de_resolve_swap_by_swizzle);
  const bool x_not_x = (fetch.Swizzle() & 7) != 0;
  const bool wide = u32(fetch.Format()) == 26;
  switch (mode) {
  case 0: return false;
  case 2: return x_not_x && fetch.Swizzle() != 0x60A;
  case 3: return x_not_x || wide;
  case 4: return (x_not_x && fetch.Swizzle() != 0x60A) || wide;
  default: return x_not_x;
  }
}

// tw2de (2026-12-27, build 616 swizzle census): log-only, identity picture.
// The GBuffer oC0/oC1 alias permutation (build615-normals) is decided by two
// values no log has carried: the resolve destination's header swizzle (which
// set view_swap_red_blue via ResolveSwapsRedBlue) and the swizzle the
// lighting bind samples it with. One line per distinct tuple, capped, so
// menu-era tuples cannot eat the quota before gameplay and the line reaches
// the Android log (TW2_PortLog; the old [swap] RGPU_INFO does not). Both
// callers run under State().mutex (the Locked contract), so the dedupe
// tables need no synchronisation of their own.
void LogSwizzleResolveDest(u32 va, u32 fmt, uint32_t width, uint32_t height, u32 header_swizzle,
                           bool swap_rb, bool depth, u32 host_format) {
  struct Seen {
    u32 va, fmt, header_swizzle, host_format;
    uint32_t width, height;
    bool swap_rb, depth;
  };
  static Seen seen[128];
  static uint32_t seen_count = 0;
  static bool overflow_said = false;
  for (uint32_t i = 0; i < seen_count; ++i) {
    const Seen &s = seen[i];
    if (s.va == va && s.fmt == fmt && s.width == width && s.height == height &&
        s.header_swizzle == header_swizzle && s.swap_rb == swap_rb && s.depth == depth &&
        s.host_format == host_format)
      return;
  }
  if (seen_count == 128) {
    if (!overflow_said) {
      overflow_said = true;
      TW2_PortLog("[swizzle] resolve dest census cap 128 reached; later distinct destinations not logged");
    }
    return;
  }
  seen[seen_count++] = {va, fmt, header_swizzle, host_format, width, height, swap_rb, depth};
  char line[256];
  std::snprintf(line, sizeof(line),
                "[swizzle] resolve dest va %08X fmt %u %ux%u header_swizzle %03X swap_rb %d depth %d "
                "host_fmt %u frame %llu",
                va, fmt, width, height, header_swizzle, swap_rb ? 1 : 0, depth ? 1 : 0, host_format,
                static_cast<unsigned long long>(g_frame));
  TW2_PortLog(line);
}

// One 1280x672 alias/own-slot/depth-words bind (path 0/1/2): bind_swizzle is
// the fetch constant's, eff_swizzle after the BC3 alpha-mask AAAA rewrite,
// header_swizzle/swap_rb the destination's own (HostTexture::view_swizzle /
// view_swap_red_blue, set at its Create). bind != header with swap_rb set is
// the x/z-permuted sample. ps_hash is 0 when the caller has no pixel shader.
void LogSwizzleAliasBind(u32 bind_va, u32 dest_va, u32 fmt, u32 dest_fmt, u32 bind_swizzle,
                         u32 eff_swizzle, u32 header_swizzle, bool swap_rb, uint64_t ps_hash,
                         uint32_t path) {
  struct Seen {
    u32 bind_va, dest_va, fmt, dest_fmt, bind_swizzle, eff_swizzle, header_swizzle;
    uint64_t ps_hash;
    uint32_t path;
    bool swap_rb;
  };
  static Seen seen[256];
  static uint32_t seen_count = 0;
  static bool overflow_said = false;
  for (uint32_t i = 0; i < seen_count; ++i) {
    const Seen &s = seen[i];
    if (s.bind_va == bind_va && s.dest_va == dest_va && s.fmt == fmt && s.dest_fmt == dest_fmt &&
        s.bind_swizzle == bind_swizzle && s.eff_swizzle == eff_swizzle &&
        s.header_swizzle == header_swizzle && s.swap_rb == swap_rb && s.ps_hash == ps_hash &&
        s.path == path)
      return;
  }
  if (seen_count == 256) {
    if (!overflow_said) {
      overflow_said = true;
      TW2_PortLog("[swizzle] alias bind census cap 256 reached; later distinct 1280x672 binds not logged");
    }
    return;
  }
  seen[seen_count++] = {bind_va, dest_va, fmt, dest_fmt, bind_swizzle, eff_swizzle, header_swizzle,
                        ps_hash, path, swap_rb};
  char line[320];
  std::snprintf(line, sizeof(line),
                "[swizzle] alias bind va %08X dest_va %08X fmt %u dest_fmt %u 1280x672 bind_swizzle %03X "
                "eff_swizzle %03X header_swizzle %03X swap_rb %d ps %016llX frame %llu path %u",
                bind_va, dest_va, fmt, dest_fmt, bind_swizzle, eff_swizzle, header_swizzle,
                swap_rb ? 1 : 0, static_cast<unsigned long long>(ps_hash),
                static_cast<unsigned long long>(g_frame), path);
  TW2_PortLog(line);
}

// GetResolveTextureLocked; 'fetch' receives the header's fetch constant.
HostTexture *ResolveTarget(u32 texture_va, plume::RenderFormat format, RenderScale scale,
                           const d3d::TextureFetchConstant *header_format, bool depth,
                           TextureFetch &fetch) {
  // tw2de (2026-10-19, render-thread proposal 3): no unconditional g_texture_epoch bump: Create and Retire bump it,
  // and so does a resolve target entry that changes (below).
  if (!texture_va)
    return nullptr;
  if (!header_format) {
    const auto *header = GuestPtr<const d3d::BaseTexture>(texture_va);
    if (!header)
      return nullptr;
    header_format = &header->Format;
  }
  fetch = TextureFetch::FromHeader(*header_format);
  if (!fetch.IsTexture())
    return nullptr;
  u32 desc[6];
  MaskedDesc(fetch, desc);

  auto &slot = TextureSlot(texture_va);
  // tw2de (2026-11-08, tw2de_fsr3_before_post): a destination resolved at two scales in a frame (a 1280x720
  // scene's colour, at its dynamic resolution for the restores after the opaque pass, then upscaled by FSR 3.1 for the
  // post-processing) keeps the other scale's texture aside and swaps them, instead of making one twice a frame.
  if (slot && slot->render_target && slot->texture && slot->host_format == format && slot->scale != scale &&
      std::memcmp(slot->desc, desc, sizeof(desc)) == 0) {
    static std::unordered_map<u32, std::unique_ptr<HostTexture>> spares;
    std::unique_ptr<HostTexture> &spare = spares[texture_va];
    if (spare && spare->texture && spare->host_format == format && spare->scale == scale &&
        std::memcmp(spare->desc, desc, sizeof(desc)) == 0) {
      std::swap(slot, spare);
      ++g_texture_epoch;
    } else {
      if (spare)
        Retire(*spare);
      spare = std::move(slot);
      ++g_texture_epoch;
    }
  }
  if (slot && (!slot->render_target || std::memcmp(slot->desc, desc, sizeof(desc)) != 0 ||
               !slot->texture || slot->host_format != format || slot->scale != scale)) {
    Retire(*slot);
    slot.reset();
  }
  if (!slot) {
    slot = std::make_unique<HostTexture>();
    slot->guest_va = texture_va;
    std::memcpy(slot->desc, desc, sizeof(desc));
    // A depth destination has one component, which the swizzle places.
    if (!Create(*slot, fetch, true, format,
                !depth && ResolveSwapsRedBlue(fetch),
                scale, !depth)) {
      RGPU_ERROR("Resolve destination {:08X}: {}x{} target creation failed", texture_va,
                 slot->width, slot->height);
      {
        // tw2de (2026-12-18): the same failure through the port logger, which is the one that reaches the log file.
        char line[200];
        std::snprintf(line, sizeof(line), "Resolve destination %08X: %ux%u target creation failed", texture_va,
                      slot->width, slot->height);
        TW2_PortLog(line);
      }
      Retire(*slot);
      return nullptr;
    }
    if (REXCVAR_GET(tw2de_diag_log))
      RGPU_INFO("[swap] resolve destination {:08X} made: fmt {} swizzle {:03X} host format {}: red and blue {}",
                texture_va, u32(fetch.Format()), fetch.Swizzle(), int(format),
                slot->view_swap_red_blue ? "exchanged" : "as stored");
    // tw2de (build 616 swizzle census): the same fact, ungated and through
    // the port logger, once per distinct destination tuple.
    LogSwizzleResolveDest(texture_va, u32(fetch.Format()), slot->width, slot->height, fetch.Swizzle(),
                          slot->view_swap_red_blue, depth, u32(format));
    // A new render target has no defined content, and D3D12 wants it
    // discarded (or cleared) before a resolve or copy writes part of it.
    if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
      TransitionTextureLocked(slot.get(), plume::RenderTextureLayout::COLOR_WRITE);
      cmd->discardTexture(slot->texture.get());
    }
  }
  // tw2de (2026-12-23, black menu): registration is not a write. gpu_written/written_frame were
  // set here, before any pixel landed, so a destination whose resolve then skipped (signature),
  // did not fit, or failed still sampled as GPU-written and passed FrontBufferWrittenLocked.
  // The resolve paths mark it (MarkResolveWrittenLocked) once the copy is queued.
  slot->used_frame = g_frame;
  {
    // tw2de (2026-12-20): when the movie surface's resolve target is registered, so the log shows whether that comes
    // before or after the upload that puts the picture in it.
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 12) {
      char line[180];
      std::snprintf(line, sizeof(line), "movie order: resolve target %08X registered op %llu frame %llu", texture_va,
                    static_cast<unsigned long long>(tw2de::renut_gpu::NoteMovieOrder()),
                    static_cast<unsigned long long>(g_frame));
      TW2_PortLog(line);
    }
  }
  HostTexture *&entry = g_resolve_targets[fetch.BasePage()];
  if (entry != slot.get()) {
    entry = slot.get();
    ++g_texture_epoch;  // tw2de (2026-10-19, render-thread proposal 3): ResolvedAlias's answer changes
  }
  return slot.get();
}

} // namespace

namespace {

// Marks the host textures of the resources unlocked since the last call.
// Unlocks of anything else (vertex buffers, textures never bound) are dropped.
void ApplyUnlocksLocked() {
  std::vector<u32> unlocked;
  {
    std::lock_guard lock(g_unlocked_mutex);
    if (g_unlocked.empty())
      return;
    unlocked.swap(g_unlocked);
  }
  for (u32 va : unlocked) {
    auto it = g_textures.find(va);
    if (it != g_textures.end() && it->second) {
      it->second->unlocked = true;
      it->second->unlock_frame = g_frame;
      it->second->lock_driven = true;
    }
  }
}

// Linear textures are the CPU-written ones. The GPU reads them when it
// executes, after the CPU is done with the frame, so an upload reads memory
// as it is at submission; reading at the draw can catch writes still in
// progress. Only bytes that changed are worth uploading: converting the font
// cache every frame cost more than anything else in Present, and hashing its
// 7 MB every frame still cost more than half a millisecond. How a texture
// changes decides how it is checked, once per frame it is bound:
// - Lock-driven: the game writes it between a Lock and D3D::UnlockResource
//   (the font cache, sub_82B8F848). An unlock uploads; the content is watched
//   for kUnlockWatchFrames after one, and checked every kLinearVerifyFrames
//   for a write that went around the unlock (which ends lock-driven).
// - Dynamic: changed at kDynamicChanges checks in a row (the XMV logo movies,
//   whose decoder writes without a Lock and may still be writing at the
//   draw). Uploaded every frame; checked every kLinearVerifyFrames for having
//   stopped changing.
// - Otherwise the content is hashed at every check.
// A write after the check shows the next frame.
// TW2 (2026-11-13, tw2de_dynamic_texture_rows): the rows of a dynamic linear texture whose pages were written since
// its last upload read them, uploaded alone (read at the next kick's flush, as a whole deferred upload is). The cards
// of its extent were just taken (ExtentClean said written). False: nothing recorded, the caller uploads it whole.
bool UploadDirtyRowsLocked(HostTexture &t, const TextureFetch &fetch) {
  static const bool on = REXCVAR_GET(tw2de_dynamic_texture_rows);
  if (!on || !tw2de::renut_gpu::StoreCardsOn() || tw2de::renut_gpu::StoreCardsVerifyOn() || !t.uploaded ||
      t.read_interval == UINT64_MAX || !t.texture)
    return false;
  if (t.mip_levels != 1 || t.depth != 1 || t.stacked || fetch.Tiled() || fetch.Dimension() != TextureDimension::Tex2D ||
      t.info.decoded_blocks || t.info.block_size != 1 || t.info.host == plume::RenderFormat::UNKNOWN ||
      t.height < 16 || t.alloc_width != t.width || t.alloc_height != t.height)
    return false;
  u32 block_width, block_height;
  FormatBlockSize(fetch.Format(), block_width, block_height);
  const TextureLevelLayout layout = GetTextureLevelLayout(fetch, 0);
  if (block_width != 1 || block_height != 1 || !layout.page || layout.in_tail || layout.pitch_texels < t.width)
    return false;
  ExportUntilePlan export_plan;
  if (PlanExportUntile(fetch, export_plan))
    return false;  // pending memexport results: the whole upload's business
  const uint32_t pitch_bytes = layout.pitch_texels * t.info.guest_block_bytes;
  const uint64_t base = (uint64_t(layout.page) << 12) + layout.offset;
  const uint32_t rows = t.height;
  const uint32_t first_page = u32(base >> 12), last_page = u32((base + uint64_t(rows) * pitch_bytes - 1) >> 12);
  // The runs of rows over written pages; two runs fewer than 4 rows apart are one.
  struct Run {
    uint32_t y0, y1;
  };
  Run runs[16];
  uint32_t run_count = 0, dirty_rows = 0;
  for (uint32_t page = first_page; page <= last_page; ++page) {
    if (!GuestPageWrittenSince(page, t.read_interval))
      continue;
    const uint64_t p0 = uint64_t(page) << 12, p1 = p0 + 4096;
    const uint32_t y0 = p0 > base ? u32((p0 - base) / pitch_bytes) : 0;
    const uint32_t y1 = std::min<uint64_t>(rows, (p1 - base + pitch_bytes - 1) / pitch_bytes);
    if (y1 <= y0)
      continue;
    if (run_count && y0 <= runs[run_count - 1].y1 + 4) {
      if (y1 > runs[run_count - 1].y1) {
        dirty_rows += y1 - std::max(y0, runs[run_count - 1].y1);
        runs[run_count - 1].y1 = y1;
      }
      continue;
    }
    if (run_count == 16)
      return false;
    runs[run_count++] = {y0, y1};
    dirty_rows += y1 - y0;
  }
  if (!run_count || uint64_t(dirty_rows) * 4 > uint64_t(rows) * 3) {
    ++g_row_upload_diag[3];
    return false;  // nothing found on the level's pages (the caller's whole upload decides), or most of it written
  }
  auto &s = State();
  plume::RenderCommandList *cmd = s.command_list;
  const uint32_t row_bytes = t.width * t.info.host_block_bytes;
  const uint32_t row_pitch = (row_bytes + 255u) / 256u * 256u;
  UploadAllocation staging[16];
  for (uint32_t i = 0; i < run_count; ++i) {
    staging[i] = s.uploads[s.frame].Allocate(uint64_t(row_pitch) * (runs[i].y1 - runs[i].y0), 512);
    if (!staging[i])
      return false;  // nothing recorded yet
  }
  // This interval, not the next kick's (which is when the rows are read, and what a whole upload records): the rows
  // left out were only seen clean now. A page written after this and found by another check before the kick (its
  // cards taken in this interval) must count as written at this texture's next check; the price is that the rows
  // uploaded now are uploaded once more then.
  t.read_interval = CardsInterval();
  t.resolve_signature = 0;
  t.export_adopt = false;
  static const uint32_t kProfileLabel = gpu_profile::Label("texture uploads");
  gpu_profile::Mark(s, kProfileLabel);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::COPY_DEST));
  t.layout = plume::RenderTextureLayout::COPY_DEST;
  const uint32_t row_texels = row_pitch / t.info.host_block_bytes;
  for (uint32_t i = 0; i < run_count; ++i) {
    const uint32_t n = runs[i].y1 - runs[i].y0;
    LevelSource src;
    src.pitch_blocks = layout.pitch_texels;
    src.height_blocks = layout.height;
    src.x_blocks = layout.tail_x_blocks;
    src.y_blocks = layout.tail_y_blocks + runs[i].y0;
    src.z_offset = layout.tail_z;
    src.base = GuestPhysicalPtr<const uint8_t>(u32(base));
    g_pending_fills.push_back({t.info, fetch, src, t.width, n, 1, static_cast<uint8_t *>(staging[i].cpu), row_pitch,
                               row_pitch * n});
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(t.texture.get(), 0, 0),
                           plume::RenderTextureCopyLocation::PlacedFootprint(staging[i].ref.ref, t.info.host, t.width, n,
                                                                             1, row_texels, staging[i].ref.offset),
                           0, runs[i].y0, 0, nullptr);
  }
  ++g_row_upload_diag[0];
  g_row_upload_diag[1] += dirty_rows;
  g_row_upload_diag[2] += rows;
  if (REXCVAR_GET(tw2de_diag_tex_made))
    TexUploadReport(false);
  return true;
}

void RefreshLinearLocked(HostTexture &t, const TextureFetch &fetch) {
  ApplyUnlocksLocked();
  auto upload = [&](uint64_t hash) {
    t.content_hash = hash;
    t.uploaded = Upload(t, fetch, true);
    KnowGuestExtent(fetch, t);
    RecomputeEmptyUpload(t);  // tw2de: after every upload, not only the first
  };
  const bool verify_due = g_frame - t.verified_frame >= kLinearVerifyFrames;
  // tw2de (2026-10-19, render-thread proposal 1): every hash through CheckedHash (the cards).
  if (!t.uploaded) {
    upload(CheckedHash(fetch, t, false));
    t.verified_frame = g_frame;
  } else if (t.lock_driven) {
    const bool watched = g_frame - t.unlock_frame < kUnlockWatchFrames;
    if (t.unlocked) {
      upload(CheckedHash(fetch, t, false));
    } else if (watched || verify_due || t.empty_upload) {
      const uint64_t hash = CheckedHash(fetch, t, false);
      if (hash != t.content_hash) {
        upload(hash);
        t.lock_driven = watched;
      }
      if (verify_due)
        t.verified_frame = g_frame;
    }
  } else if (t.dynamic) {
    if (verify_due) {
      const uint64_t hash = CheckedHash(fetch, t, false);
      t.dynamic = hash != t.content_hash;
      t.changes = 0;
      t.content_hash = hash;
      t.verified_frame = g_frame;
    }
    // tw2de (2026-10-19, render-thread proposal 1): not uploaded again while the cards prove no page written since
    // the last upload read it (the GPU's copy holds those bytes).
    KnowGuestExtent(fetch, t);
    if (!t.empty_upload && tw2de::renut_gpu::StoreCardsOn() && !tw2de::renut_gpu::StoreCardsVerifyOn() &&
        ExtentClean(t, t.read_interval)) {
      tw2de::renut_gpu::CountTextureCards(uint64_t(t.sample_sizes[0]) + t.sample_sizes[1], 2);
    } else if (!UploadDirtyRowsLocked(t, fetch)) {  // TW2 (2026-11-13, tw2de_dynamic_texture_rows)
      t.uploaded = Upload(t, fetch, true);
      RecomputeEmptyUpload(t);
    }
  } else {
    const uint64_t hash = CheckedHash(fetch, t, false);
    if (hash != t.content_hash) {
      upload(hash);
      t.dynamic = ++t.changes >= kDynamicChanges;
      t.verified_frame = g_frame;
    } else {
      t.changes = 0;
    }
  }
  t.unlocked = false;
}

// The backstop (kEvictPressureSlots, kEvictMemoryShare): with the bindless
// table filling up or video memory near its budget, the host textures idle
// for a while go.
void EvictIdleTexturesLocked() {
  const bool slots = Video::TextureSlotsInUseLocked() >= kEvictPressureSlots;
  GpuMemoryUsage memory;
  if (!slots) {
    memory = QueryGpuMemory(State().device.get());
    if (!memory.valid || !memory.local_budget ||
        double(memory.local_used) < double(memory.local_budget) * kEvictMemoryShare) {
      return;
    }
  }
  DropParkedLocked();  // tw2de (2026-11-05): memory or slots short: the parked textures go first
  std::vector<u32> idle;
  const bool keep_gpu_written = tw2de::renut_gpu::KeepGpuWritten();  // tw2de
  for (const auto &[va, t] : g_textures) {
    if (t && t->gpu_written && keep_gpu_written)
      continue;  // tw2de: only the GPU has its content (tw2de_renut_keep_gpu_written)
    const uint64_t limit = t && t->gpu_written ? kEvictIdleGpuFrames : kEvictIdleFrames;
    if (!t || g_frame - t->used_frame >= limit)
      idle.push_back(va);
  }
  for (u32 va : idle) {
    NoteTextureReleased(va, kWhyIdle);  // tw2de (2026-11-05, [texburst])
    ReleaseHostTextureLocked(va);
  }
  if (slots) {
    RGPU_WARN("Textures: bindless table nearly full; {} idle host textures released ({} of {} "
              "slots in use)",
              idle.size(), Video::TextureSlotsInUseLocked(), kTextureDescriptorCount);
  } else if (!idle.empty()) {
    RGPU_WARN("Textures: video memory near its budget ({} of {} MB); {} idle host textures "
              "released",
              memory.local_used >> 20, memory.local_budget >> 20, idle.size());
  }
}

// tw2de (2026-10-17): tw2de_renut_memory_policy (tw2de_renut_tuning.h). Every kColdCheckFrames frames, with less
// than tw2de_renut_textures_reserve_mb left of the GPU memory budget (the driver's, VK_EXT_memory_budget: real
// footprints) or the bindless table three quarters full, the cold host textures go: not bound for kColdFrames frames
// (sa2-nx's kFramesNoUsageForDrop), so no command list still to run reads them (2 frames in flight; a slot given back
// is reused only once its frame has finished, DrainSlot) and a texture in use is never re-uploaded over and over. A
// released texture is made again from guest memory when bound, as it was made the first time. Never one the GPU wrote
// (tw2de_renut_keep_gpu_written). If every texture is warm nothing goes: better a larger cache than thrash. Renut's
// backstop above stays (85 % of the budget, 600 frames), sized for a PC's video memory.
constexpr uint64_t kColdCheckFrames = 32;
constexpr uint64_t kColdFrames = 120;

void EvictColdTexturesLocked(uint64_t reserve) {
  const bool slots = Video::TextureSlotsInUseLocked() >= kEvictPressureSlots;
  uint64_t left = 0, used = 0, budget = 0;
  bool budget_pressure = false;
  // Batch 6 (audit H 3.1): byte-based trigger for Android, where the budget
  // above is heap-size-derived (no VK_EXT_memory_budget in plume's VMA) and
  // the reserve may never fire before the LMK. Host-texture bytes past the
  // cap, or resolve-destination bytes past theirs, evict oldest-first down
  // to a target instead of the all-or-nothing cold sweep. Resolve
  // destinations are only taken past their byte cap and after
  // kEvictIdleGpuFrames idle (content loss beats an LMK kill), despite
  // keep-gpu-written; warm textures are never taken.
#if defined(__ANDROID__)
  constexpr uint64_t kTextureByteCap = 1024ull << 20;
  constexpr uint64_t kTextureByteTarget = 896ull << 20;
  constexpr uint64_t kResolveByteCap = 256ull << 20;
  constexpr uint64_t kResolveByteTarget = 192ull << 20;
  uint64_t texture_bytes = 0, resolve_bytes = 0;
  for (const auto &[va, t] : g_textures) {
    if (!t || !t->texture)
      continue;
    const uint64_t bytes = HostTextureBytes(*t);
    texture_bytes += bytes;
    if (t->gpu_written)
      resolve_bytes += bytes;
  }
  const bool byte_pressure = texture_bytes > kTextureByteCap;
  const bool resolve_pressure = resolve_bytes > kResolveByteCap;
#else
  const bool byte_pressure = false;
  const bool resolve_pressure = false;
#endif
  if (!slots && !byte_pressure && !resolve_pressure) {
    const GpuMemoryUsage memory = QueryGpuMemory(State().device.get());
    if (!memory.valid)
      return;
    // The device-local heaps where there are any (a PC's video memory); otherwise the shared ones.
    const bool local = memory.local_budget != 0;
    budget = local ? memory.local_budget : memory.shared_budget;
    used = local ? memory.local_used : memory.shared_used;
    if (!budget)
      return;
    left = budget > used ? budget - used : 0;
    if (left >= reserve)
      return;
    budget_pressure = true;
  }
  DropParkedLocked();  // tw2de (2026-11-05): memory or slots short: the parked textures go first
  const bool keep_gpu_written = tw2de::renut_gpu::KeepGpuWritten();
  std::vector<u32> cold;
#if defined(__ANDROID__)
  if ((byte_pressure || resolve_pressure) && !slots && !budget_pressure) {
    struct Candidate {
      u32 va;
      uint64_t idle_since;
      uint64_t bytes;
      bool gpu_written;
    };
    std::vector<Candidate> candidates;
    for (const auto &[va, t] : g_textures) {
      if (!t || !t->texture)
        continue;
      const uint64_t last = std::max(t->used_frame, t->written_frame);
      const uint64_t limit = t->gpu_written ? kEvictIdleGpuFrames : kColdFrames;
      if (g_frame - last >= limit)
        candidates.push_back({va, last, HostTextureBytes(*t), t->gpu_written});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate &a, const Candidate &b) { return a.idle_since < b.idle_since; });
    uint64_t freed = 0;
    for (const Candidate &c : candidates) {
      const bool want = (!c.gpu_written && texture_bytes > kTextureByteTarget) ||
                        (c.gpu_written && resolve_bytes > kResolveByteTarget);
      if (!want)
        continue;
      cold.push_back(c.va);
      texture_bytes -= std::min(texture_bytes, c.bytes);
      if (c.gpu_written)
        resolve_bytes -= std::min(resolve_bytes, c.bytes);
      freed += c.bytes;
    }
    static uint32_t byte_logged = 0;
    if (!cold.empty() && byte_logged++ < 32) {
      char line[260];
      std::snprintf(line, sizeof(line),
                    "texture byte eviction: %zu cold host textures released, %llu MB freed "
                    "(textures now %llu MB, resolve %llu MB; caps 1024/256 MB, "
                    "tw2de_renut_memory_policy)",
                    cold.size(), static_cast<unsigned long long>(freed >> 20),
                    static_cast<unsigned long long>(texture_bytes >> 20),
                    static_cast<unsigned long long>(resolve_bytes >> 20));
      TW2_PortLog(line);
    }
  } else
#endif
  {
    for (const auto &[va, t] : g_textures) {
      if (t && t->gpu_written && keep_gpu_written)
        continue;
      const uint64_t limit = t && t->gpu_written ? kEvictIdleGpuFrames : kColdFrames;
      if (!t || g_frame - t->used_frame >= limit)
        cold.push_back(va);
    }
  }
  for (u32 va : cold) {
    NoteTextureReleased(va, kWhyCold);  // tw2de (2026-11-05, [texburst])
    ReleaseHostTextureLocked(va);
  }
  tw2de::renut_gpu::CountReserveEviction(cold.size());
  static uint32_t logged = 0;
  if (!cold.empty() && logged++ < 32) {
    if (slots) {
      RGPU_WARN("Textures: bindless table three quarters full (tw2de_renut_memory_policy); {} cold host textures "
                "released ({} of {} slots in use)",
                cold.size(), Video::TextureSlotsInUseLocked(), kTextureDescriptorCount);
    } else if (budget_pressure) {
      RGPU_WARN("Textures: {} MB of the GPU memory budget left ({} of {} MB used), under the {} MB reserve "
                "(tw2de_renut_memory_policy); {} cold host textures released",
                left >> 20, used >> 20, budget >> 20, reserve >> 20, cold.size());
    }
  }
}

} // namespace

uint64_t g_texture_frame = 1;  // tw2de (2026-10-19): g_frame, read inline by TextureFrameLocked

uint64_t g_texture_epoch = 1;  // tw2de (2026-10-19, CPU proposal 2)
uint64_t g_depth_epoch = 1;    // tw2de (2026-10-19, render-thread proposal 3)

void AdvanceTextureFrameLocked() {
  TexBurstReportLocked(g_frame);  // tw2de (2026-11-05): the frame just ended
  ++g_frame;
  g_texture_frame = g_frame;
  // tw2de (2026-12-22, black menu): periodic post-refresh facts for small textures, from the frame advance
  // itself, so the series exists even if binds are memoised away and proves g_frame advances. Pure reads of
  // guest memory (full extent, physical addresses); capped, empty/unuploaded first so the atlases are not
  // crowded out by glyphs. The first-bind facts line prints before any refresh and proved nothing.
  // Perf (2026-12-25): pure diagnostics (full-extent scans + a flushed log
  // line per texture); picture proven in 571, so opt-in only now.
  // Perf round 2: ask on the 60-frame cadence itself, not latched at the
  // first frame advance (which can precede the game dir being set and
  // would miss a flag added beside default.xex for a same-APK diag run).
  // One cached flag ask per 60 frames; default off, zero scans.
  if (g_frame % 60 == 0 && TW2_FlagFilePresent("tw2-texture-periodic.txt")) {
    uint32_t lines = 0;
    for (int pass = 0; pass < 2 && lines < 8; ++pass) {
      for (const auto &[va, slot] : g_textures) {
        if (lines >= 8)
          break;
        if (!slot || !slot->texture || slot->width > 512 || slot->height > 512 || slot->resolves != 0)
          continue;
        const bool interesting = slot->empty_upload || !slot->uploaded;
        if ((pass == 0) != interesting)
          continue;
        HostTexture &t = *slot;
        uint64_t nonzero = 0, total = 0;
        ExtentNonzeroWords(t, nonzero, total);
        char line[512];
        std::snprintf(line, sizeof(line),
                      "texture periodic: frame %llu va %08X data %08X extent %u nonzero_words %llu/%llu uploaded %d "
                      "gpu_written %d empty_upload %d content %016llX last %016llX checked %llu lock %d dynamic %d "
                      "sample_known %d %ux%u guest_format %u host_format %u mips %u",
                      (unsigned long long)g_frame, va, t.sample_known ? (t.sample_pages[0] << 12) : 0u,
                      t.sample_sizes[0] + t.sample_sizes[1], (unsigned long long)nonzero,
                      (unsigned long long)total, int(t.uploaded), int(t.gpu_written), int(t.empty_upload),
                      (unsigned long long)t.content_hash, (unsigned long long)t.last_hash,
                      (unsigned long long)t.checked_frame, int(t.lock_driven), int(t.dynamic),
                      int(t.sample_known), t.width, t.height, u32(t.guest_format), u32(t.host_format),
                      t.mip_levels);
        TW2_PortLog(line);
        ++lines;
      }
    }
  }
  namespace ft = tw2de::frame_timing;
  {
    ft::PartScope part(ft::kPartTexUnlocks);
    ApplyUnlocksLocked();
  }
  if (g_frame % kEvictCheckFrames == 0) {
    ft::PartScope part(ft::kPartTexIdleEvict);
    EvictIdleTexturesLocked();
  }
  // tw2de: tw2de_renut_memory_policy.
  if (const uint64_t reserve = tw2de::renut_gpu::TextureReserveBytes(); reserve && g_frame % kColdCheckFrames == 0) {
    ft::PartScope part(ft::kPartTexColdEvict);
    EvictColdTexturesLocked(reserve);
  }
}

void ReleaseHostTexturesInMemoryLocked(u32 physical, u32 size) {
  if (!size)
    return;
  const u32 first_page = (physical & 0x1FFFFFFFu) >> 12;
  const u32 end_page = first_page + ((size + 0xFFFu) >> 12);
  auto inside = [&](u32 page) { return page >= first_page && page < end_page; };
  std::vector<u32> gone;
  for (const auto &[va, t] : g_textures) {
    if (!t)
      continue;
    const u32 base_page = t->desc[1] >> 12;
    const u32 mip_page = t->desc[5] >> 12;
    if (inside(base_page) || (mip_page && inside(mip_page)))
      gone.push_back(va);
  }
  for (u32 va : gone) {
    NoteTextureReleased(va, kWhyMemory);  // tw2de (2026-11-05, [texburst])
    ReleaseHostTextureLocked(va);
  }
}

void NoteTextureUnlocked(u32 resource_va) {
  std::lock_guard lock(g_unlocked_mutex);
  g_unlocked.push_back(resource_va);
}

void FlushTextureFillsLocked() {
  const auto start = std::chrono::steady_clock::now();  // tw2de (2026-10-28): TakeTextureUploadReport
  for (const PendingFill &f : g_pending_fills) {
    ReadLevelParallel(f.info, f.fetch, f.src, f.blocks_w, f.blocks_h, f.depth, f.dst, f.row_pitch,
                      f.slice_pitch);
    // tw2de (2026-12-24, atlas probe): the deferred guest read just
    // happened; report the bytes that were actually uploaded.
    if (f.probe_va)
      NoteBc3AtlasUpload(f.probe_va, f.fetch, f.probe_host_format, "deferred-upload", -1, -1, -1);
  }
  g_upload_stats.fills += uint32_t(g_pending_fills.size());
  g_tex_fill_diag[0] += g_pending_fills.size();  // TW2 (2026-11-13, tw2de_diag_tex_made)
  g_tex_fill_diag[2] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
  g_upload_stats.fill_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  g_pending_fills.clear();
}

HostTexture *FindHostTextureLocked(u32 texture_va) {
  auto it = g_textures.find(texture_va);
  return it != g_textures.end() ? it->second.get() : nullptr;
}

void ReleaseHostTextureLocked(u32 texture_va) {
  auto it = g_textures.find(texture_va);
  if (it == g_textures.end())
    return;
  Retire(*it->second);
  if (TextureMemo &memo = TextureMemoFor(texture_va); memo.va == texture_va)
    memo = {};
  g_textures.erase(it);
}

// tw2de (2026-10-19, tw2de_deko3d_barrier_lean): a layout only read in, both sides: deko3d has no image layouts,
// and two reads need no ordering.
bool ReadOnlyLayout(plume::RenderTextureLayout layout) {
  return layout == plume::RenderTextureLayout::SHADER_READ || layout == plume::RenderTextureLayout::DEPTH_READ ||
         layout == plume::RenderTextureLayout::COPY_SOURCE || layout == plume::RenderTextureLayout::RESOLVE_SOURCE;
}

void TransitionTextureLocked(HostTexture *texture, plume::RenderTextureLayout layout) {
  if (!texture || !texture->texture || texture->layout == layout)
    return;
  if (IsDeko3D() && tw2de::renut_gpu::Deko3DBarrierLeanOn() && ReadOnlyLayout(texture->layout) &&
      ReadOnlyLayout(layout)) {
    texture->layout = layout;
    return;
  }
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!cmd)
    return;
  // work860: RESOLVE_SOURCE was missing here (surfaces.cpp has it):
  // a resolve reads in TRANSFER, so the barrier's dst stage must be
  // COPY, not GRAPHICS -- with lean barriers dropping BOTTOM_OF_PIPE
  // the GRAPHICS mask carried no transfer visibility at all. No
  // current caller transitions a texture to RESOLVE_SOURCE, so this
  // is latent until one does.
  const bool copy = layout == plume::RenderTextureLayout::COPY_DEST ||
                    layout == plume::RenderTextureLayout::COPY_SOURCE ||
                    layout == plume::RenderTextureLayout::RESOLVE_SOURCE ||
                    layout == plume::RenderTextureLayout::RESOLVE_DEST;
  cmd->barriers(copy ? plume::RenderBarrierStage::COPY : plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(texture->texture.get(), layout));
  texture->layout = layout;
}

// tw2de (diagnostic, tw2de_frame_dump): the host texture a draw samples at 'texture_va' read back from the GPU as
// it is (level 0, slice 0) into <dir>/tex_<va>.bin with a text header (format, size, row pitch), once per dump.
// tw2de (2026-10-31): also the frame dump's probe (draw.cpp FrameDumpProbeLocked).
uint32_t DumpBlockBytes(plume::RenderFormat f, uint32_t &block) {
  using F = plume::RenderFormat;
  block = 1;
  switch (f) {
  case F::BC1_UNORM: case F::BC4_UNORM: case F::BC4_SNORM: block = 4; return 8;
  case F::BC2_UNORM: case F::BC3_UNORM: case F::BC5_UNORM: case F::BC5_SNORM: case F::BC7_UNORM: block = 4; return 16;
  case F::R8_UNORM: case F::R8_SNORM: case F::R8_UINT: return 1;
  case F::R8G8_UNORM: case F::R8G8_SNORM: case F::R16_UNORM: case F::R16_FLOAT: case F::R16_SNORM: return 2;
  case F::R8G8B8A8_UNORM: case F::R8G8B8A8_SNORM: case F::B8G8R8A8_UNORM: case F::R16G16_UNORM:
  case F::R16G16_FLOAT: case F::R32_FLOAT: case F::R16G16_SNORM: return 4;
  case F::R16G16B16A16_UNORM: case F::R16G16B16A16_FLOAT: case F::R32G32_FLOAT: case F::R16G16B16A16_SNORM: return 8;
  case F::R10G10B10A2_UNORM: return 4;  // tw2de (2026-10-25, tw2de_deko3d_native_formats)
  case F::R5G6B5_UNORM: case F::R5G5B5A1_UNORM: case F::R4G4B4A4_UNORM: return 2;
  case F::R32G32B32A32_FLOAT: return 16;
  default: return 0;
  }
}

uint64_t TextureFrameForLog() { return g_frame; }

static HostTexture *DumpSourceLocked(u32 texture_va, const TextureFetch &fetch) {
  HostTexture *t = FindHostTextureLocked(texture_va);
  if (!t || !t->texture || (!t->gpu_written && !t->uploaded)) {
    auto it = g_resolve_targets.find(fetch.BasePage());
    if (it != g_resolve_targets.end() && it->second && it->second->texture)
      t = it->second;
  }
  return t;
}

uint64_t DumpContentSignatureLocked(u32 texture_va, const TextureFetch &fetch) {
  const HostTexture *t = DumpSourceLocked(texture_va, fetch);
  // tw2de (2026-10-27, the glitched minimap): the game's art too (uploaded from guest memory), once per frame
  // dump, as the GPU has it: the textures of the draws that show it.
  if (!t || !t->texture || (!t->gpu_written && !t->uploaded))
    return 0;
  return ((uint64_t(uintptr_t(t)) * 0x9E3779B97F4A7C15ull) ^ (t->gpu_written ? t->resolve_signature : t->content_hash)) |
         1u;
}

void DumpTextureLocked(u32 texture_va, const TextureFetch &fetch, const std::string &dir, int draw) {
  HostTexture *t = DumpSourceLocked(texture_va, fetch);
  if (!t || !t->texture || t->dimension != TextureDimension::Tex2D)
    return;
  uint32_t block = 1;
  const uint32_t unit = DumpBlockBytes(t->host_format, block);
  if (!unit)
    return;
  const uint32_t w = std::max(t->scale.Size(t->width), 1u), h = std::max(t->scale.Size(t->height), 1u);
  const uint32_t bw = (w + block - 1) / block, bh = (h + block - 1) / block;
  // rows of 256 bytes (D3D12's placed footprint pitch)
  const uint32_t row_bytes = ((bw * unit) + 255) & ~255u;
  const uint32_t row_texels = row_bytes / unit * block;
  auto &s = State();
  std::unique_ptr<plume::RenderBuffer> readback =
      s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(row_bytes) * bh));
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!readback || !cmd)
    return;
  const plume::RenderTextureLayout before = t->layout;
  TransitionTextureLocked(t, plume::RenderTextureLayout::COPY_SOURCE);
  const plume::RenderBox box(0, 0, int32_t(bw * block), int32_t(bh * block));
  cmd->copyTextureRegion(
      plume::RenderTextureCopyLocation::PlacedFootprint(readback.get(), t->host_format, bw * block, bh * block, 1,
                                                        row_texels),
      plume::RenderTextureCopyLocation::Subresource(t->texture.get(), 0, 0), 0, 0, 0, &box);
  detail::SubmitAndWaitLocked(s);
  if (const auto *data = static_cast<const uint8_t *>(readback->map())) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    // tw2de (2026-10-22): with the draw that sampled it, as a texture is dumped again whenever a resolve changed it.
    const std::string name = draw >= 0 ? fmt::format("tex_{:08X}_d{:04}.bin", texture_va, draw)
                                       : fmt::format("tex_{:08X}.bin", texture_va);
    std::ofstream out(std::filesystem::path(dir) / name, std::ios::binary);
    const std::string head = fmt::format("RNTEX1 format {} width {} height {} row {} blocks {}x{} unit {} block {} "
                                         "guest_format {} gpu_written {} fetch {:08X} {:08X} {:08X} {:08X} {:08X} "
                                         "{:08X}\n",
                                         u32(t->host_format), w, h, row_bytes, bw, bh, unit, block,
                                         u32(t->guest_format), t->gpu_written, fetch.dword[0], fetch.dword[1],
                                         fetch.dword[2], fetch.dword[3], fetch.dword[4], fetch.dword[5]);
    out.write(head.data(), std::streamsize(head.size()));
    out.write(reinterpret_cast<const char *>(data), std::streamsize(size_t(row_bytes) * bh));
    readback->unmap();
  }
  Video::RetireLocked(std::move(readback));
  // tw2de (2026-10-27, the glitched minimap): a texture made from guest memory is also written as guest memory
  // holds it now (<name>_guest.bin, its base level untiled on the CPU, as Upload reads it), so the dump shows whether
  // the GPU's copy is stale (guest memory changed and the texture was not uploaded again) or the memory is wrong.
  if (!t->gpu_written && t->info.conversion == TexelConversion::Copy && !t->info.decoded_blocks &&
      fetch.Dimension() == TextureDimension::Tex2D && !fetch.Stacked()) {
    const TextureLevelLayout layout = GetTextureLevelLayout(fetch, 0);
    u32 gw = 0, gh = 0, gd = 0;
    fetch.Size(gw, gh, gd);
    u32 block_width = 1, block_height = 1;
    FormatBlockSize(fetch.Format(), block_width, block_height);
    const uint32_t gbs = t->info.block_size;
    const uint32_t gbw = (gw + gbs - 1) / gbs, gbh = (gh + gbs - 1) / gbs;
    const uint32_t grow = ((gbw * t->info.host_block_bytes) + 255) & ~255u;
    if (layout.page && gbw && gbh) {
      LevelSource src;
      src.pitch_blocks = layout.pitch_texels / block_width;
      src.height_blocks = layout.height / block_height;
      src.x_blocks = layout.tail_x_blocks;
      src.y_blocks = layout.tail_y_blocks;
      src.z_offset = layout.tail_z;
      src.base = GuestPhysicalPtr<const uint8_t>((layout.page << 12) + layout.offset);
      if (src.base) {
        std::vector<uint8_t> rows(size_t(grow) * gbh);
        ReadLevel(t->info, fetch, src, gbw, gbh, 1, rows.data(), grow, grow * gbh);
        const std::string gname = draw >= 0 ? fmt::format("tex_{:08X}_d{:04}_guest.bin", texture_va, draw)
                                            : fmt::format("tex_{:08X}_guest.bin", texture_va);
        std::ofstream gout(std::filesystem::path(dir) / gname, std::ios::binary);
        const std::string head = fmt::format(
            "RNTEX1 format {} width {} height {} row {} blocks {}x{} unit {} block {} guest_format {} gpu_written "
            "false source guest page {:05X} content_hash {:016X} fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}\n",
            u32(t->host_format), gw, gh, grow, gbw, gbh, t->info.host_block_bytes, gbs, u32(t->guest_format),
            layout.page, t->content_hash, fetch.dword[0], fetch.dword[1], fetch.dword[2], fetch.dword[3],
            fetch.dword[4], fetch.dword[5]);
        gout.write(head.data(), std::streamsize(head.size()));
        gout.write(reinterpret_cast<const char *>(rows.data()), std::streamsize(rows.size()));
      }
    }
  }
  TransitionTextureLocked(t, before == plume::RenderTextureLayout::UNKNOWN ? plume::RenderTextureLayout::SHADER_READ
                                                                            : before);
}

// TW2 (2026-11-13, tw2de_diag_tex_made): the host textures made, by their data's base page.
namespace {
struct TexMadeEntry {
  uint32_t count = 0, headers = 0, last_va = 0, first_va = 0, fmt = 0, w = 0, h = 0, mips = 0, why_mask = 0;
  uint64_t bytes = 0;
};
void TexMadeDiag(u32 texture_va, const TextureFetch &fetch, uint32_t why) {
  static std::unordered_map<uint32_t, TexMadeEntry> made;
  static uint64_t total = 0, by_why[8] = {}, first_frame = 0;
  static auto last = std::chrono::steady_clock::now();
  if (!total)
    first_frame = g_frame;
  TexMadeEntry &e = made[fetch.BasePage()];
  ++e.count;
  ++total;
  ++by_why[why & 7];
  if (e.last_va != texture_va)
    ++e.headers;
  if (!e.first_va)
    e.first_va = texture_va;
  e.last_va = texture_va;
  e.fmt = u32(fetch.Format());
  u32 d;
  fetch.Size(e.w, e.h, d);
  e.mips = fetch.MaxMipLevel() - std::min(fetch.MinMipLevel(), fetch.MaxMipLevel()) + 1;
  e.why_mask |= 1u << why;
  u32 pages[2] = {}, sizes[2] = {};
  TextureGuestExtent(fetch, pages, sizes);
  e.bytes = uint64_t(sizes[0]) + sizes[1];
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::seconds(10))
    return;
  std::vector<std::pair<uint32_t, TexMadeEntry>> top(made.begin(), made.end());
  std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second.count > b.second.count; });
  uint64_t repeated = 0, repeated_bytes = 0, all_bytes = 0;
  for (const auto &t : top) {
    all_bytes += t.second.bytes * t.second.count;
    if (t.second.count > 1) {
      repeated += t.second.count - 1;
      repeated_bytes += t.second.bytes * (t.second.count - 1);
    }
  }
  std::string line;
  for (size_t i = 0; i < top.size() && i < 16; ++i) {
    const TexMadeEntry &t = top[i].second;
    line += fmt::format(" | base {:05X} x{} ({} headers, first {:08X} last {:08X}) fmt {} {}x{} mips {} {} KB why {:X}",
                        top[i].first, t.count, t.headers, t.first_va, t.last_va, t.fmt, t.w, t.h, t.mips,
                        t.bytes >> 10, t.why_mask);
  }
  RGPU_INFO("[texmade] {} frames: {} host textures made ({:.1f} MB of guest data), {} different data; made again {} "
            "times ({:.1f} MB); by reason: new {} desc {} scale {} idle {} cold {} memory {}{}",
            g_frame - first_frame, total, double(all_bytes) / (1 << 20), made.size(), repeated,
            double(repeated_bytes) / (1 << 20), by_why[0], by_why[1], by_why[2], by_why[3], by_why[4], by_why[5], line);
  made.clear();
  total = 0;
  std::fill(std::begin(by_why), std::end(by_why), 0);
  last = now;
}
}  // namespace

// TW2 (2026-11-14, tw2de_lookahead).
bool SameHostTextureDataLocked(const HostTexture &t, const u32 dwords[6]) {
  TextureFetch fetch;
  std::memcpy(fetch.dword, dwords, sizeof(fetch.dword));
  u32 desc[6];
  MaskedDesc(fetch, desc);
  return SameData(desc, t.desc);
}

namespace {
// tw2de (2026-12-20): where the movie's frame texture is in guest memory, so it can be read on a clock instead of only
// when the game happens to bind it with an exponent-adjusted fetch. The 14:06 run read it at four binds near the start
// and never again, which cannot say whether the decoder writes a frame at second 200.
std::atomic<uint32_t> g_movie_data{0};
std::atomic<uint32_t> g_movie_pitch{0};
std::atomic<uint32_t> g_movie_height{0};
std::atomic<uint32_t> g_movie_va{0};

// tw2de (2026-12-23, batch 2a D1): does the guest extent hold a picture? The old byte-verify sampled
// only the top 64 rows (naming: 4), so a letterboxed or dark-topped picture read as zero and the
// seq was consumed on the false zero. Sample four windows spread over the whole extent instead,
// same total reads (64 rows' worth at stride 64), bounded by the level's slice size.
bool GuestPictureNonzero(const uint8_t *gp, const TextureLevelLayout &level) {
  if (!gp)
    return false;
  uint64_t extent = level.slice_bytes;
  if (!extent)
    extent = uint64_t(level.pitch_texels) * 4u * std::max<uint32_t>(level.height, 1u);
  if (!extent)
    return false;
  uint64_t window = std::min<uint64_t>(uint64_t(level.pitch_texels) * 4u * 16u, 256u << 10);
  if (window < 64)
    window = 64;
  if (window > extent)
    window = extent;
  for (uint32_t q = 0; q < 4; ++q) {
    uint64_t at = extent * q / 4;
    if (at + window > extent)
      at = extent - window;
    for (uint64_t i = 0; i < window; i += 64)
      if (gp[at + i] != 0)
        return true;
  }
  return false;
}

// Batch 2a D1: a sampled-zero picture does not consume its seq until the retry budget runs out.
// Returns true when the seq should now be consumed (budget exhausted); the caller logs the give-up.
bool MovieSeqZeroRetryExhausted(HostTexture &t, uint64_t seq) {
  if (t.movie_seq_retry_seq != seq) {
    t.movie_seq_retry_seq = seq;
    t.movie_seq_retries = 0;
  }
  return ++t.movie_seq_retries >= 8;
}

// tw2de (2026-12-24, dedicated movie upload image): the decoded picture's
// own host image. The owner is the resolve destination: a render-target
// image a resolve overwrites every frame, which the movie gate then
// re-uploads the picture into. On the device that image samples
// (0,0,0,1) at the decisive bind while the upload, descriptor, sampler
// and present all record correctly, and CI (lavapipe) cannot reproduce
// it. The picture now uploads into a dedicated child instead: not a
// render target, one mip level, guest size, identity scale, created
// with the owner's view_swap_red_blue so the sampled R/B order is
// exactly the owner image's (the critical colour pin: without it the
// child would swap red and blue against the resolve content). Binds
// sample the child while it holds the current picture; a zero guest
// picture switches back to the owner (the resolved content, as
// before); any failure falls back to the owner without consuming
// movie_seq, so the next bind retries. MarkResolveWrittenLocked is
// unchanged: it still re-arms owner.movie_seq, so the gate re-uploads
// into the child after a resolve exactly as it re-uploaded into the
// owner - only the image changed. The child slot is written once at
// creation, so a held-seq re-upload writes no descriptor.
void NoteMovieBindingSource(HostTexture &owner, bool child_bound) {
  if (owner.movie_upload_bound != child_bound) {
    owner.movie_upload_bound = child_bound;
    ++g_texture_epoch;  // the sampled source switched: memoised binds are stale
  }
}

HostTexture *EnsureMovieUploadLocked(HostTexture &owner, const TextureFetch &fetch) {
  u32 width = 0, height = 0, depth = 0;
  fetch.Size(width, height, depth);
  if (fetch.Format() != GpuTextureFormat::Fmt8_8_8_8 ||
      fetch.Dimension() != TextureDimension::Tex2D || fetch.Stacked() || depth != 1 ||
      owner.dimension != TextureDimension::Tex2D || owner.stacked || owner.depth != 1)
    return nullptr;
  if (owner.movie_upload) {
    HostTexture &child = *owner.movie_upload;
    if (child.texture && !child.render_target && child.mip_levels == 1 &&
        child.host_format == owner.host_format && child.alloc_width == width &&
        child.alloc_height == height)
      return &child;
    return nullptr;  // shape no longer matches: fall back to the owner
  }
  auto child = std::make_unique<HostTexture>();
  child->guest_va = owner.guest_va;
  std::memcpy(child->desc, owner.desc, sizeof(child->desc));
  if (!Create(*child, fetch, false, plume::RenderFormat::UNKNOWN, owner.view_swap_red_blue,
              RenderScale{}, false, true) ||
      !child->texture || child->render_target || child->mip_levels != 1 ||
      child->host_format != owner.host_format || child->width != width ||
      child->height != height || child->alloc_width != width ||
      child->alloc_height != height) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
      char line[220];
      std::snprintf(line, sizeof(line),
                    "movie dedicated upload image FAILED: va %08X %ux%u host_format %u vs owner %u; "
                    "falling back to the resolve image, seq not consumed",
                    owner.guest_va, width, height, u32(child->host_format),
                    u32(owner.host_format));
      TW2_PortLog(line);
    }
    Retire(*child);
    return nullptr;
  }
  child->movie = true;
  owner.movie_upload = std::move(child);
  {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
      char line[220];
      HostTexture &made = *owner.movie_upload;
      std::snprintf(line, sizeof(line),
                    "movie dedicated upload image: va %08X child slot %u (owner slot %u) %ux%u "
                    "host_format %u swap_rb %d single level, not a render target",
                    owner.guest_va, made.slot, owner.slot, made.alloc_width, made.alloc_height,
                    u32(made.host_format), made.view_swap_red_blue ? 1 : 0);
      TW2_PortLog(line);
    }
  }
  return owner.movie_upload.get();
}

// Bind the dedicated child for picture 'newest' when it holds it or
// after uploading it. The caller has byte-verified a nonzero guest
// picture whenever newest != owner.movie_seq (zero guest bytes keep
// the old owner path and its retry budget untouched). Returns 2 when
// this bind uploaded, 1 when the child already held the picture
// (exp-variant / second-VA bind after the seq was consumed: the owner
// image no longer holds the picture, so these must sample the child
// too), 0 on failure (caller binds the owner, seq unconsumed).
// 'alias_path' keeps each path's upload call: the alias path's
// RefreshLinearLocked, the non-alias path's Upload + extent/empty
// recompute.
int BindMovieUploadLocked(HostTexture &owner, const TextureFetch &fetch, u32 effective_swizzle,
                          uint64_t newest, bool alias_path, BindEffects *fx,
                          TextureBinding &binding) {
  HostTexture *child = EnsureMovieUploadLocked(owner, fetch);
  if (!child)
    return 0;
  // tw2de (2026-12-26, frozen background): merged movie-child keying.
  // (1) Instinct seq342: key the child by guest data address as well as
  // picture seq -- one owner fed by two VAs pointing at different decode
  // buffers (0D24C000 via 43505500, 0D263000 via 435054C0 in the 599 log)
  // sampled the other buffer's picture while seq said "current" for both.
  // (2) Seq-advance grace expiry: identification by movie data page is
  // forever, so in gameplay the scene/post resolve destination over that
  // page is still "the movie"; when the decoder stops, newest freezes,
  // guest bytes stay nonzero, and the held child covered the live
  // resolved scene while UI on other targets stayed live (599 frozen
  // background). A held picture may cover the owner only while the seq
  // advanced recently (menu/loading loops advance every frame, so they
  // are untouched); after the grace the owner -- the live resolve --
  // wins. Returning 0 makes both callers bind the owner.
  const TextureLevelLayout child_level = GetTextureLevelLayout(fetch, 0);
  const uint32_t child_data = (child_level.page << 12) + child_level.offset;
  static uint64_t seq_seen = 0;
  static uint64_t seq_advance_frame = 0;
  if (newest > seq_seen) {
    seq_seen = newest;
    seq_advance_frame = g_frame;
  }
  const bool seq_stale = seq_advance_frame != 0 && g_frame > seq_advance_frame + 120;
  const bool data_mismatch = owner.movie_upload_data != 0 && owner.movie_upload_data != child_data;
  if (seq_stale) {
    static std::atomic<unsigned> said{0};
    const unsigned n = said.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4 || n % 600 == 0) {
      char line[240];
      std::snprintf(line, sizeof(line),
                    "[movie-child] held picture expired: owner va %08X picture %llu held %llu frames, "
                    "owner resolve wins (expiry %u)",
                    owner.guest_va, (unsigned long long)newest,
                    (unsigned long long)(g_frame - seq_advance_frame), n);
      TW2_PortLog(line);
    }
    NoteMovieBindingSource(owner, false);
    return 0;
  }
  bool zero_mismatch = false;
  if (data_mismatch && newest == owner.movie_seq) {
    // Caller byte-verified only a new seq; a different address at a held
    // seq must prove it holds a picture before it replaces the child
    // (599 log: 0D24C000 is all-zero for a stretch, so an address-change
    // bind can land on the zero page). Zero source never overwrites a
    // child holding a real picture: keep the previous picture (Instinct
    // seq347); the stale-seq expiry above still lets the owner win once
    // the decoder has stopped, so this cannot freeze gameplay forever.
    const auto *gp = child_data >= 0x1000u ? GuestPhysicalPtr<const uint8_t>(child_data) : nullptr;
    zero_mismatch = !GuestPictureNonzero(gp, child_level);
    if (zero_mismatch) {
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
        char line[220];
        std::snprintf(line, sizeof(line),
                      "[movie-child] address change to zero page %08X (child holds %08X picture %llu): "
                      "keeping previous picture",
                      child_data, owner.movie_upload_data, (unsigned long long)newest);
        TW2_PortLog(line);
      }
    }
  }
  int uploaded = 1;
  if (newest != owner.movie_seq || (data_mismatch && !zero_mismatch)) {
    if (alias_path) {
      child->uploaded = false;  // a full upload, not a hash comparison
      RefreshLinearLocked(*child, fetch);
    } else {
      child->uploaded = Upload(*child, fetch, false);
      KnowGuestExtent(fetch, *child);
      RecomputeEmptyUpload(*child);
    }
    if (!child->uploaded)
      return 0;  // fallback: owner bound by the caller, seq not consumed
    owner.movie_seq = newest;
    owner.movie_seq_retries = 0;
    owner.movie_upload_seq = newest;
    owner.movie_upload_data = child_data;
    uploaded = 2;
  } else if (owner.movie_upload_seq != newest ||
             (owner.movie_upload_data != child_data && !zero_mismatch)) {
    return 0;  // seq consumed elsewhere (zero give-up): owner content stands
  }
  owner.movie = true;
  owner.used_frame = g_frame;
  child->used_frame = g_frame;
  TransitionTextureLocked(child, plume::RenderTextureLayout::SHADER_READ);
  if (fx) {
    fx->transition[0] = child;
    fx->float_sampled = false;
  }
  binding.dimension = TextureDimension::Tex2D;
  binding.empty_upload = child->empty_upload;
  binding.gpu_written = false;
  binding.census_gen = child->content_hash ^ (owner.movie_upload_seq * 0x9E3779B97F4A7C15ull);
  binding.eff_swizzle = effective_swizzle;
  binding.slot = SlotForSwizzle(*child, effective_swizzle);
  binding.stacked = false;
  binding.scale = RenderScale{};
  binding.lod_scale = RenderScale{};
  binding.drs_code = 0;
  NoteMovieBindingSource(owner, true);
  return uploaded;
}
}  // namespace

// Round693 checker naming (log-only, no behaviour change): 688/689
// convicted point magnification only where a census already named it
// (lighting fetch7 ao-s7, AO-final fetch1, normal-down fetch0) and
// forced those samplers linear. No census names the remaining post
// chain: a half/quarter/eighth-res render target point-sampled by any
// other PS (bloom/halo composite, DOF, fog) bakes the same squares
// invisibly -- [fog-census] post names only draws INTO <=640 targets
// (or 1280 fetching fmt36), so a composite into the 1280 HDR target
// fetching a 640 bloom dest is never named, and [checker-mip]
// single-level excludes render targets by construction. Name every
// distinct point-mag bind of a 96..768 x 48..432 render-target /
// gpu-written 2D texture (ps+slot+va+size+fmt+filt deduped, cap 256,
// summary every 100k, cap overflow counted not silent) so one device
// log prices that share exactly and scopes any next forcing by
// ps+fetch. Class: 1 = PS already has a 688/689-forced fetch (this
// bind may be a different, unforced fetch of the same PS -- read the
// slot), 2 = AO lighting variant with s7 by shader inventory but NOT
// forced and never bind-censused (71EC664F/DDB5AD71/12C2830D),
// 3 = known depth/luminance producer (point by design, discount),
// 0 = other (the candidates). Called on the main bind path and the
// alias path; memo/chain-reuse hits are named in draw.cpp
// FillTextures ([point-rt] path memo). Movie/depth-words early
// returns are excluded by design (not colour upscales).
static void LogPointRtBind(u32 texture_va, const TextureFetch &device_fetch, const HostTexture &t,
                           uint64_t ps_hash, uint32_t fetch_slot, const char *path) {
  // work1021d checker/haze census (log-only, no behaviour change, no
  // flag): [point-rt] below names only point-mag small RT binds and
  // [checker1013] excludes render_target/gpu_written by construction,
  // so the whole RT chain -- the haze composite population -- has no
  // denominator in any held log: linear-mag RT binds, scene-size RT
  // binds, and RT binds with no host chain to minify into are all
  // invisible, and a point-rt count cannot be read as a share of
  // anything. Count every RT/gpu-written bind reaching this main/
  // alias entry (FillTextures memo hits and chain-reuse bypass it,
  // so weight is memo-miss binds, not draws -- same caveat as
  // checker1013, stated in the line) by mag/min/mip class, size
  // tier, guest LOD range, host chain (extra_levels = scaled-resolve
  // host mips; mip_levels includes them), bias and aniso. The priced
  // cell is linmin-nochain-small: a half-res RT minified with linear
  // filtering and no chain samples level 0 whole (shimmer/checker in
  // the composite), the linear twin of the point-mag squares.
  // Summary log-spaced 1/100/1k/10k/100k.
  if (t.render_target || t.gpu_written) {
    // work1039b movement: plain counters, not atomic -- function-local,
    // read only by this block's log lines; LogPointRtBind is called only
    // from BindTextureLocked (render-thread only, textures.cpp:28 note;
    // plain point_rt_seen/distinct below already assume it). Every RT/
    // gpu-written memo-miss bind paid 1 + up to ~16 atomic RMWs for
    // log-only counts; draw.cpp census scopes (1036b-1038b) missed
    // textures.cpp. Same counts/log shape, no escape existed or added.
    static unsigned long long rt1021_total = 0, rt1021_alias = 0,
        rt1021_non2d = 0, rt1021_words = 0, rt1021_mag_point = 0,
        rt1021_min_point = 0, rt1021_mip_point = 0, rt1021_mip_basemap = 0,
        rt1021_small = 0, rt1021_scene = 0, rt1021_tiny = 0,
        rt1021_lod00 = 0, rt1021_minlod_pos = 0, rt1021_nochain = 0,
        rt1021_extra = 0, rt1021_bias_neg = 0, rt1021_aniso_le1 = 0,
        rt1021_linmin_nochain_small = 0, rt1021_pointmag_small = 0;
    const unsigned long long n1021 =
        ++rt1021_total;
    const bool mag_point1021 =
        device_fetch.MagFilter() == TextureFilter::Point;
    const bool min_point1021 =
        device_fetch.MinFilter() == TextureFilter::Point;
    const bool small1021 = t.width >= 96 && t.width <= 768 &&
                           t.height >= 48 && t.height <= 432;
    const bool nochain1021 = t.mip_levels <= 1 && t.extra_levels == 0;
    if (path && path[0] == 'a')
      ++rt1021_alias;
    if (t.dimension != TextureDimension::Tex2D)
      ++rt1021_non2d;
    if (t.words)
      ++rt1021_words;
    if (mag_point1021)
      ++rt1021_mag_point;
    if (min_point1021)
      ++rt1021_min_point;
    if (device_fetch.MipFilter() == TextureFilter::Point)
      ++rt1021_mip_point;
    if (device_fetch.MipFilter() == TextureFilter::BaseMap)
      ++rt1021_mip_basemap;
    if (small1021)
      ++rt1021_small;
    if (t.width >= 1024)
      ++rt1021_scene;
    if (t.width < 96 || t.height < 48)
      ++rt1021_tiny;
    if (device_fetch.MinMipLevel() == 0 && device_fetch.MaxMipLevel() == 0)
      ++rt1021_lod00;
    if (device_fetch.MinMipLevel() > 0)
      ++rt1021_minlod_pos;
    if (nochain1021)
      ++rt1021_nochain;
    if (t.extra_levels > 0)
      ++rt1021_extra;
    if (device_fetch.LodBias() < 0)
      ++rt1021_bias_neg;
    if (device_fetch.Anisotropy() <= 1)
      ++rt1021_aniso_le1;
    if (!min_point1021 && nochain1021 && small1021)
      ++rt1021_linmin_nochain_small;
    if (mag_point1021 && small1021)
      ++rt1021_pointmag_small;
    if (n1021 == 1 || n1021 == 100 || n1021 == 1000 || n1021 == 10000 ||
        n1021 % 100000 == 0) {
      auto load1021 = [](unsigned long long a) { return a; };
      char line[512];
      std::snprintf(line, sizeof(line),
                    "[rt1021] binds %llu alias %llu non2d %llu words %llu "
                    "mag-point %llu min-point %llu mip-point %llu "
                    "mip-basemap %llu small %llu scene1024 %llu tiny %llu "
                    "lod00 %llu minlod-pos %llu nochain %llu extra-levels "
                    "%llu bias-neg %llu aniso-le1 %llu "
                    "linmin-nochain-small %llu pointmag-small %llu "
                    "(RT denominator, memo-miss binds not draws, log-only)",
                    n1021, load1021(rt1021_alias), load1021(rt1021_non2d),
                    load1021(rt1021_words), load1021(rt1021_mag_point),
                    load1021(rt1021_min_point), load1021(rt1021_mip_point),
                    load1021(rt1021_mip_basemap), load1021(rt1021_small),
                    load1021(rt1021_scene), load1021(rt1021_tiny),
                    load1021(rt1021_lod00), load1021(rt1021_minlod_pos),
                    load1021(rt1021_nochain), load1021(rt1021_extra),
                    load1021(rt1021_bias_neg), load1021(rt1021_aniso_le1),
                    load1021(rt1021_linmin_nochain_small),
                    load1021(rt1021_pointmag_small));
      TW2_PortLog(line);
    }
  }
  if (!(t.render_target || t.gpu_written) || t.dimension != TextureDimension::Tex2D ||
      device_fetch.MagFilter() != TextureFilter::Point || t.width < 96 || t.width > 768 ||
      t.height < 48 || t.height > 432)
    return;
  static unsigned long long point_rt_total = 0;
  static unsigned long long point_rt_capped = 0;
  const unsigned long long point_rt_n =
      ++point_rt_total;
  struct PointRtKey {
    uint64_t ps;
    uint32_t va, slot, w, h, fmt, filt;
    bool operator==(const PointRtKey &o) const {
      return ps == o.ps && va == o.va && slot == o.slot && w == o.w && h == o.h && fmt == o.fmt &&
             filt == o.filt;
    }
  };
  // work1000: log-only dedupe was an unordered_map probe per point-mag
  // bind reaching here. Direct-mapped 512 slots holding the full key:
  // one probe, exact key compare; a collision evicts, so a key can be
  // named again and the distinct count is approximate (still capped at
  // 256, overflow still counted). Nothing the bind reads is written.
  struct PointRtSlot {
    PointRtKey key{};
    bool valid = false;
  };
  static PointRtSlot point_rt_seen[512];
  static uint32_t point_rt_distinct = 0;
  const PointRtKey point_rt_key{ps_hash, texture_va, fetch_slot, t.width, t.height,
                                u32(t.guest_format),
                                u32(device_fetch.MagFilter()) | (u32(device_fetch.MinFilter()) << 4) |
                                    (u32(device_fetch.MipFilter()) << 8) |
                                    (u32(device_fetch.Address(0)) << 12) |
                                    (u32(device_fetch.Address(1)) << 16)};
  uint64_t point_rt_hash = point_rt_key.ps ^ (uint64_t(point_rt_key.va) << 32) ^
                           (uint64_t(point_rt_key.slot) << 24) ^ (uint64_t(point_rt_key.w) << 12) ^
                           point_rt_key.h ^ (uint64_t(point_rt_key.fmt) << 40) ^
                           (uint64_t(point_rt_key.filt) << 48);
  point_rt_hash ^= point_rt_hash >> 33;
  point_rt_hash *= 0xff51afd7ed558ccdull;
  point_rt_hash ^= point_rt_hash >> 33;
  PointRtSlot &point_rt_slot = point_rt_seen[point_rt_hash & 511u];
  bool point_rt_new = false;
  if (!(point_rt_slot.valid && point_rt_slot.key == point_rt_key)) {
    if (point_rt_distinct < 256) {
      point_rt_slot = {point_rt_key, true};
      ++point_rt_distinct;
      point_rt_new = true;
    } else {
      ++point_rt_capped;
    }
  }
  if (!point_rt_new && point_rt_n % 100000 != 0)
    return;
  const uint32_t point_rt_ps = uint32_t(ps_hash >> 32);
  const int point_rt_class =
      (point_rt_ps == 0x5FCF0FEFu || point_rt_ps == 0xBEA67AEEu || point_rt_ps == 0x6D0CC9A7u ||
       point_rt_ps == 0x9AA5D944u || point_rt_ps == 0x9D074374u)
          ? 1
      : (point_rt_ps == 0x71EC664Fu || point_rt_ps == 0xDDB5AD71u || point_rt_ps == 0x12C2830Du)
          ? 2
      : (point_rt_ps == 0x6EC8AD2Du || point_rt_ps == 0xB4B6B220u || point_rt_ps == 0x69018B8Cu ||
         point_rt_ps == 0x33382DC4u || point_rt_ps == 0x216AF39Bu || point_rt_ps == 0x29F6B9DCu ||
         point_rt_ps == 0xBDFEED56u || point_rt_ps == 0xDA57E571u)
          ? 3
          : 0;
  char line[384];
  std::snprintf(line, sizeof(line),
                "[point-rt] path %s ps %016llX fetch %u va %08X dest_va %08X guest fmt %u host %u "
                "%ux%u addr %u/%u filt %u/%u/%u exp %d swz %03X rt %d gpu-written %d class %d "
                "frame %llu (#%llu distinct %zu capped %llu; point-mag render target, log-only)",
                path, (unsigned long long)ps_hash, fetch_slot, texture_va, t.guest_va,
                u32(t.guest_format), u32(t.host_format), t.width, t.height,
                u32(device_fetch.Address(0)), u32(device_fetch.Address(1)),
                u32(device_fetch.MagFilter()), u32(device_fetch.MinFilter()),
                u32(device_fetch.MipFilter()), device_fetch.ExpAdjust(), device_fetch.Swizzle(),
                int(t.render_target), int(t.gpu_written), point_rt_class,
                (unsigned long long)g_frame, point_rt_n, size_t(point_rt_distinct),
                point_rt_capped);
  TW2_PortLog(line);
}

TextureBinding BindTextureLocked(u32 texture_va, const TextureFetch &device_fetch, BindEffects *fx,
                                 uint64_t ps_hash, uint32_t fetch_slot) {
  // tw2de (2026-12-23, black menu): BC3 atlases whose colour half is entirely zero and whose alpha half is
  // nonzero are alpha masks (the 256x256 UI atlas: colour 0/4096 blocks, alpha texels 36% -- glyph
  // atlases are sparse, no density gate; see DecodeBc3AtlasBlocks). Sampled identity they are
  // (0,0,0,a): SrcAlpha blending paints black whatever the tint, which is the black menu. Their view maps
  // alpha into every channel (swizzle 0x6DB = A,A,A,A, not AAAW as earlier comments said: output alpha
  // stays the mask alpha, which SrcAlpha blending needs) so tint*mask produces the glyph colour;
  // tw2-no-alpha-mask-rgb.txt restores identity. Recorded by the bc3-halves probe below, keyed by
  // (VA, data address) so a VA reused by another texture does not inherit the mask swizzle, and
  // checked once the fetch/data are known (below), not by VA alone here.
  // Batch 3 E3: identity includes size and format, so a VA+data reused at another size/format
  // (or a texture resized in place) does not inherit the mask verdict and is re-probed.
  struct AlphaMaskRecord {
    u32 va = 0;
    u32 data = 0;
    u32 width = 0;
    u32 height = 0;
    u32 format = 0;
  };
  static AlphaMaskRecord tw2_alpha_masks[512] = {};
  static std::atomic<unsigned> tw2_alpha_mask_count{0};
  static std::atomic<unsigned> tw2_alpha_mask_next{0};  // ring eviction once full (E1)
  // work1000: the identity scan below ran on every bind (every
  // FillTextures memo miss). A 1024-entry direct-mapped memo answers it
  // in one probe, validated by a version that bumps on every table
  // mutation (insert, ring eviction, stale clear), so a memo answer is
  // exactly the scan's answer for the table as it stands; a collision
  // or a mutation falls back to the full scan, unchanged. Render
  // thread only, like the table itself.
  struct AlphaMaskMemo {
    AlphaMaskRecord identity{};
    uint32_t version = 0;
    bool result = false;
    bool valid = false;
  };
  static AlphaMaskMemo tw2_alpha_mask_memo[1024];
  static uint32_t tw2_alpha_mask_version = 1;
  auto tw2_alpha_mask_mutated = [] {
    if (++tw2_alpha_mask_version == 0) {  // wrapped: no memo entry may survive
      for (auto &entry : tw2_alpha_mask_memo)
        entry.valid = false;
      tw2_alpha_mask_version = 1;
    }
  };
  bool tw2_alpha_mask = false;
  // tw2de (2026-12-22): the texture's guest data address, kept for the two probes below that outlive the block it is
  // computed in (it is a local of the fetch resolution, not of the function).
  uint32_t tw2_bind_data = 0;
  // tw2de (2026-11-06, [texburst]): every bind timed (with the frame timing diagnostic), split by whether it made a
  // host texture: run a267c133's area entry had 25.8 ms of texture time on the render thread, 13.6 of it uploads, 1.8
  // made, 0.5 content checks, the rest not measured.
  struct BindTimer {
    bool on = false;
    uint32_t made_before = 0;
    std::chrono::steady_clock::time_point t0;
    ~BindTimer() {
      if (!on)
        return;
      --g_bind_depth;
      uint32_t made = 0;
      for (uint32_t i = 0; i < kWhyCount; ++i)
        made += g_texburst.made[i];
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      if (made != made_before) {
        ++g_texburst.binds_made;
        g_texburst.bind_made_ms += ms;
      } else {
        ++g_texburst.binds_kept;
        g_texburst.bind_kept_ms += ms;
      }
    }
  } bind_timer;
  if (g_bind_depth == 0 && tw2de::frame_timing::On()) {
    ++g_bind_depth;
    bind_timer.on = true;
    for (uint32_t i = 0; i < kWhyCount; ++i)
      bind_timer.made_before += g_texburst.made[i];
    bind_timer.t0 = std::chrono::steady_clock::now();
  }
  TextureBinding binding;
  binding.dimension = HostDimension(device_fetch);
  binding.slot = NullSlot(binding.dimension);
  if (!texture_va)
    return binding;
  const auto *header = GuestPtr<const d3d::BaseTexture>(texture_va);
  if (!header)
    return binding;
  TextureFetch fetch = TextureFetch::FromHeader(header->Format);
  // SetTexture copied the header into the device's fetch constant. A header
  // that no longer matches it was a temporary the game has overwritten since
  // (a command buffer runs after its recording thread's stack moved on); the
  // device's copy is what the GPU reads.
  if (!fetch.IsTexture() || fetch.BasePage() != device_fetch.BasePage())
    fetch = device_fetch;
  if (!fetch.IsTexture())
    return binding;

  u32 desc[6];
  MaskedDesc(fetch, desc);
  // tw2de (2026-10-18, the one-frame colour flashes): a header read while the game rewrites it (Ryujinx run 34: a
  // bloom level's header with dwords 3-5 still zero, read as a 1D texture of other data) dropped the resolve's texture
  // and made one from guest memory. The device's copy, taken at SetTexture, is what the GPU reads: it wins whenever the
  // two describe different data.
  if (device_fetch.IsTexture() && std::memcmp(fetch.dword, device_fetch.dword, sizeof(fetch.dword)) != 0) {
    u32 device_desc[6];
    MaskedDesc(device_fetch, device_desc);
    if (!SameData(desc, device_desc)) {
      static uint32_t logged = 0;
      if (logged++ < 16)
        RGPU_INFO("[flash] frame {}: texture {:08X} bound by the device's fetch constant: its header describes other "
                  "data (desc {:08X} {:08X} {:08X} vs the device's {:08X} {:08X} {:08X})",
                  g_frame, texture_va, desc[1], desc[2], desc[5], device_desc[1], device_desc[2], device_desc[5]);
      fetch = device_fetch;
      std::memcpy(desc, device_desc, sizeof(desc));
    } else {
      // tw2de (2026-10-20, the colour flash, tw2de_renut_device_swizzle): the same data, other described fields.
      // SetTexture copies dwords 0, 3 and 5 of the header into the device's fetch constant as they are (signs, pitch,
      // tiling; swizzle, number format, exponent adjust; dimension, packed mips, mip address) and changes only dword
      // 4's mip levels (the sampler's MinMipLevel / MaxMipLevel; d3d_native_state.cpp SetTexture): a header that
      // differs in 0, 3 or 5 is stale. Games build headers as stack temporaries (RenderDoc capture of Ryujinx, frame
      // 5437: a bloom level's header rewritten with the swizzle 1,1,0,0 turned the whole frame yellow); the device's
      // copy is what the GPU reads. The periodic report counts them ("[flash] header vs device", by dword).
      u32 differ = 0;
      for (int i = 0; i < 6; ++i)
        differ |= desc[i] != device_desc[i] ? 1u << i : 0u;
      if (differ) {
        tw2de::renut_gpu::CountHeaderDescDiffer(differ);
        if (fetch.Swizzle() != device_fetch.Swizzle())
          tw2de::renut_gpu::CountDeviceSwizzle(uint32_t(g_frame));
        if (differ & 0x29u) {
          static uint32_t logged = 0;
          if (logged++ < 16)
            RGPU_INFO("[flash] frame {}: texture {:08X} sampled through the device's fetch constant{}: its header (same "
                      "data) is stale: dword0 {:08X}/{:08X} dword3 {:08X}/{:08X} dword5 {:08X}/{:08X} (header/device)",
                      g_frame, texture_va, tw2de::renut_gpu::DeviceSwizzleOn() ? "" : " NOT (key off)", desc[0],
                      device_desc[0], desc[3], device_desc[3], desc[5], device_desc[5]);
          if (tw2de::renut_gpu::DeviceSwizzleOn()) {
            fetch = device_fetch;
            std::memcpy(desc, device_desc, sizeof(desc));
          }
        }
      }
    }
  }
  const u32 swizzle = fetch.Swizzle();
  binding.eff_swizzle = swizzle;  // tw2de census2: AAAA rewrite overrides below
  // tw2de (2026-10-20, SASRT's finding): Renut does not apply the fetch constant's exponent adjust (the result times
  // 2^adjust). Counted, so a log shows whether the game uses it (the "[renut] exponent adjust" line).
  bool tw2_is_movie = false, tw2_filled = false;  // tw2de (2026-12-20): the movie's surface, and whether the fill ran
  // tw2de (2026-12-22): the level's guest address for EVERY bind. It used to be computed only inside the exponent
  // adjust branch below, so for every ordinary texture it stayed 0, and the "texture the port has never written, whose
  // guest memory holds a picture" path - gated on this being a real address - could never fire for a UI atlas. The
  // atlases were sampled from an uninitialised image: black, at 2,071 presents, with the draws, the state, the
  // resolve and the scan-out all proven good. The movie logic below keeps its own copy for its own reasons.
  const TextureLevelLayout level = GetTextureLevelLayout(fetch, 0);
  const uint32_t data = (level.page << 12) + level.offset;
  tw2_bind_data = data;
  u32 tw2_bind_w = 0, tw2_bind_h = 0, tw2_bind_d = 0;
  fetch.Size(tw2_bind_w, tw2_bind_h, tw2_bind_d);
  const u32 tw2_bind_format = u32(fetch.Format());
  {
    uint64_t memo_hash = (uint64_t(texture_va) << 32) ^ data ^ (uint64_t(tw2_bind_w) << 20) ^
                         (uint64_t(tw2_bind_h) << 8) ^ tw2_bind_format;
    memo_hash ^= memo_hash >> 33;
    memo_hash *= 0xff51afd7ed558ccdull;
    memo_hash ^= memo_hash >> 33;
    AlphaMaskMemo &memo = tw2_alpha_mask_memo[memo_hash & 1023u];
    if (memo.valid && memo.version == tw2_alpha_mask_version &&
        memo.identity.va == texture_va && memo.identity.data == data &&
        memo.identity.width == tw2_bind_w && memo.identity.height == tw2_bind_h &&
        memo.identity.format == tw2_bind_format) {
      tw2_alpha_mask = memo.result;
    } else {
      for (unsigned i = 0, n = tw2_alpha_mask_count.load(std::memory_order_relaxed); i < n && i < 512; ++i)
        tw2_alpha_mask |= tw2_alpha_masks[i].va == texture_va && tw2_alpha_masks[i].data == data &&
                          tw2_alpha_masks[i].width == tw2_bind_w && tw2_alpha_masks[i].height == tw2_bind_h &&
                          tw2_alpha_masks[i].format == tw2_bind_format;
      memo = {{texture_va, data, tw2_bind_w, tw2_bind_h, tw2_bind_format},
              tw2_alpha_mask_version, tw2_alpha_mask, true};
    }
  }
  // tw2de (2026-12-22): movie identification on EVERY bind, not only exponent-adjusted ones: a movie bind
  // without an adjust was never identified or filled. Naming (below, inside the adjust branch) is NOT hoisted:
  // naming every empty texture would poison the draw-drop and always-hash rules. The fill itself keeps its
  // old frequency on adjusted binds, and on unadjusted binds runs only for a picture it has not filled yet,
  // so hoisting cannot call it more often per picture than the sequence advances.
  const uint64_t tw2_movie_seq = TW2_UsmPictureSeq != nullptr ? TW2_UsmPictureSeq() : 0;
  {
    const uint32_t movie_va = tw2de::renut_gpu::EmptyMovieTexture();
    const uint32_t movie_data = g_movie_data.load(std::memory_order_relaxed);
    tw2_is_movie = (movie_va != 0 && texture_va == movie_va) || (movie_data != 0 && data == movie_data);
    if (tw2_is_movie)
      tw2de::renut_gpu::NoteMovieTextureVa(texture_va);
    if (tw2_is_movie && TW2_UsmFillSurface != nullptr && level.pitch_texels != 0) {
      static std::atomic<uint64_t> filled_seq{0};
      static std::atomic<uint32_t> filled_data{0};
      const bool due = fetch.ExpAdjust() != 0 ||
                       (tw2_movie_seq != 0 &&
                        (tw2_movie_seq != filled_seq.load(std::memory_order_relaxed) ||
                         data != filled_data.load(std::memory_order_relaxed)));
      if (due) {
        u32 tw2_gw = 0, tw2_gh = 0, tw2_gd = 0;
        fetch.Size(tw2_gw, tw2_gh, tw2_gd);
        // tw2de (2026-12-23, 51919ac log): data is a GPU PHYSICAL address. The fill used to add it to the
        // guest VIRTUAL base, so decoded pictures landed in memory the uploader (GuestPhysicalPtr) never
        // reads: fill claimed colour, guest bytes stayed zero, seq given up, black. Hand over the exact
        // host pointer the uploader reads.
        tw2_filled = TW2_UsmFillSurface(data, GuestPhysicalPtr<uint8_t>(data), level.pitch_texels, tw2_gh, fetch.Tiled(), fetch.Endian());
        if (tw2_filled && tw2_movie_seq != 0) {
          filled_seq.store(tw2_movie_seq, std::memory_order_relaxed);
          filled_data.store(data, std::memory_order_relaxed);
        }
      }
    }
  }
  // tw2de (2026-12-22, black menu): the atlases are filled and uploaded, yet invisible. A BC3 block is an
  // 8-byte alpha half and an 8-byte colour half; the 256 atlas has exactly half its 8-byte words non-zero, so
  // one half is entirely zero in guest memory. Which half, and the swizzle/endian the fetch carries, decide
  // whether the sampled alpha (or colour) is zero by construction. Once per VA, capped.
  if (u32(fetch.Format()) == 20u) {
    // tw2de (2026-12-23, black menu): the probe was one-shot for the first 64 BC3 VAs ever, keyed
    // by VA forever: an atlas preceded by 64 other BC3 textures was never probed, a partially
    // filled first bind (colour present, or alpha still sparse) claimed the VA for good, and a
    // reused VA inherited the verdict. Now: up to 512 identities keyed by (VA, data, block
    // count), re-probed while a mask verdict is not yet dense (colour half zero, sparse
    // alpha: applied at once, but may still be filling), at most 8 attempts per identity;
    // logging stays capped at 64 lines.
    struct Bc3Probe {
      u32 va = 0;
      u32 data = 0;
      u32 blocks = 0;
      u32 width = 0;
      u32 height = 0;
      u32 format = 0;
      u32 attempts = 0;
      bool decisive = false;
    };
    static Bc3Probe bc3_probes[512] = {};
    static std::atomic<unsigned> bc3_probe_count{0};
    static std::atomic<unsigned> bc3_probe_next{0};  // ring eviction once full (E1)
    static std::atomic<unsigned> bc3_said{0};
    // work1000: every fmt20 bind scanned the probe table to learn its
    // probe is decisive (or attempts-exhausted) and skip the decode. A
    // 1024-entry direct-mapped memo, validated by a version bumped on
    // every probe mutation (insert, eviction, attempts/decisive
    // update), answers that skip in one probe; anything else falls
    // back to the full scan + decode exactly as before. Render thread
    // only, like the table itself.
    struct Bc3ProbeMemo {
      u32 va = 0, data = 0, blocks = 0, width = 0, height = 0, format = 0;
      uint32_t version = 0;
      bool valid = false;
    };
    static Bc3ProbeMemo bc3_probe_memo[1024];
    static uint32_t bc3_probe_version = 1;
    auto bc3_probe_mutated = [] {
      if (++bc3_probe_version == 0) {  // wrapped: no memo entry may survive
        for (auto &entry : bc3_probe_memo)
          entry.valid = false;
        bc3_probe_version = 1;
      }
    };
    u32 bw = 0, bh = 0, bd = 0;
    fetch.Size(bw, bh, bd);
    const u32 blocks_w = bw / 4, blocks_h = bh / 4;
    const u32 blocks = blocks_w * blocks_h;
    Bc3Probe *probe = nullptr;
    uint64_t bc3_memo_hash = (uint64_t(texture_va) << 32) ^ data ^ (uint64_t(blocks) << 16) ^
                             (uint64_t(bw) << 24) ^ (uint64_t(bh) << 8) ^ tw2_bind_format;
    bc3_memo_hash ^= bc3_memo_hash >> 33;
    bc3_memo_hash *= 0xff51afd7ed558ccdull;
    bc3_memo_hash ^= bc3_memo_hash >> 33;
    Bc3ProbeMemo &bc3_memo = bc3_probe_memo[bc3_memo_hash & 1023u];
    const bool bc3_memo_skip = bc3_memo.valid && bc3_memo.version == bc3_probe_version &&
                               bc3_memo.va == texture_va && bc3_memo.data == data &&
                               bc3_memo.blocks == blocks && bc3_memo.width == bw &&
                               bc3_memo.height == bh && bc3_memo.format == tw2_bind_format;
    if (!bc3_memo_skip)
      for (unsigned i = 0, n = bc3_probe_count.load(std::memory_order_relaxed); i < n && i < 512; ++i)
        if (bc3_probes[i].va == texture_va && bc3_probes[i].data == data && bc3_probes[i].blocks == blocks &&
            bc3_probes[i].width == bw && bc3_probes[i].height == bh && bc3_probes[i].format == tw2_bind_format)
          probe = &bc3_probes[i];
    if (!bc3_memo_skip && probe && (probe->decisive || probe->attempts >= 8))
      bc3_memo = {texture_va, data, blocks, bw, bh, tw2_bind_format, bc3_probe_version, true};
    // tw2de (2026-12-24, build 565): no size cap. A colour-half-zero BC3
    // larger than 256 KiB was never probed, never got the AAAA view, and
    // sampled identity as exactly (0,0,0,a) - the 565 frame signature.
    // Large textures are probed strided (<=16K sampled blocks, same work
    // bound as the old cap); the mask verdict is over the sampled blocks.
    if (!bc3_memo_skip && blocks_w && blocks_h && (!probe || (!probe->decisive && probe->attempts < 8))) {
      // tw2de (2026-12-24, F26): decoder-based, not raw half-nonzero.
      // Colour index bytes over zero endpoints are not colour (every
      // decoded texel is RGB 0) yet the raw count withheld the AAAA
      // view and sampled (0,0,0,a); alpha endpoints zero with indices
      // selecting the literal 255 are dense alpha the raw endpoint
      // read missed. The decoder walks tiled/linear with the level
      // pitch, SwapEndian with the fetch endian (8in16 on device),
      // bounded by the guest extent from 'data' (extent 0 unreadable).
      uint32_t extent_pages[2] = {}, extent_sizes[2] = {};
      TextureGuestExtent(fetch, extent_pages, extent_sizes);
      const uint32_t extent = extent_sizes[0] > level.offset ? extent_sizes[0] - level.offset : 0;
      const auto *base = data >= 0x1000u && extent ? GuestPhysicalPtr<const uint8_t>(data) : nullptr;
      const Bc3AtlasReport rep =
          DecodeBc3AtlasBlocks(base, extent, bw, bh, level.pitch_texels, fetch.Tiled(), fetch.Endian());
      const u32 alpha_half = rep.alpha_blocks_nonzero;
      const u32 colour_half = rep.colour_blocks_nonzero;
      const u32 sampled_blocks = rep.sampled;
      const u32 alpha_ep_max = std::max(rep.first_a0, rep.first_a1);
      // Both halves zero: not filled yet. Do not claim the identity; say it on a later bind.
      if (alpha_half + colour_half != 0) {
        // Batch 3 E1: once the probe table is full, a new identity evicts the oldest slot
        // (ring) instead of rescanning in full on every bind with the mask never applied.
        // Work stays bounded: one scan per identity until decisive (<=8 attempts), and a
        // re-scan only if the identity was evicted and binds again.
        if (!probe) {
          if (bc3_probe_count.load(std::memory_order_relaxed) < 512) {
            probe = &bc3_probes[bc3_probe_count.fetch_add(1, std::memory_order_relaxed)];
          } else {
            probe = &bc3_probes[bc3_probe_next.fetch_add(1, std::memory_order_relaxed) % 512];
            static std::atomic<unsigned> evict_said{0};
            if (evict_said.fetch_add(1, std::memory_order_relaxed) < 4)
              TW2_PortLog("texture bc3 probe table full (512): evicting oldest identity (ring), "
                          "mask still applied for new identities");
          }
          *probe = Bc3Probe{texture_va, data, blocks, bw, bh, tw2_bind_format, 0, false};
          bc3_probe_mutated();  // work1000: memo answers predate the insert/eviction
        }
        const bool mask = rep.verdict == Bc3AtlasVerdict::MaskByDesign;
        const bool colour_present = rep.colour_ep_zero < sampled_blocks;
        if (probe) {
          ++probe->attempts;
          // Decisive: colour endpoints present (not a mask), or a dense mask. A sparse
          // mask (569 glyph atlas: alpha texels 36%) is applied immediately below but
          // re-probed on later binds, so colour arriving in place drops it via the
          // stale-verdict path instead of being greyed for good.
          probe->decisive = colour_present || (mask && rep.AlphaDense());
          bc3_probe_mutated();  // work1000: attempts/decisive moved
        }
        if (colour_present && tw2_alpha_mask) {
          // E3: this identity now has colour (content changed in place, or its probe record
          // was evicted and the re-probe disagrees): drop the stale mask verdict.
          for (unsigned i = 0, n = tw2_alpha_mask_count.load(std::memory_order_relaxed); i < n && i < 512; ++i)
            if (tw2_alpha_masks[i].va == texture_va && tw2_alpha_masks[i].data == data &&
                tw2_alpha_masks[i].width == bw && tw2_alpha_masks[i].height == bh &&
                tw2_alpha_masks[i].format == tw2_bind_format)
              tw2_alpha_masks[i] = AlphaMaskRecord{};
          tw2_alpha_mask_mutated();  // work1000: memo answers predate the clear
          tw2_alpha_mask = false;
          static std::atomic<unsigned> stale_said{0};
          if (stale_said.fetch_add(1, std::memory_order_relaxed) < 16) {
            char stale_line[200];
            std::snprintf(stale_line, sizeof(stale_line),
                          "texture alpha mask stale: va %08X data %08X %ux%u now has colour; "
                          "mask verdict dropped frame %llu",
                          texture_va, data, bw, bh, (unsigned long long)g_frame);
            TW2_PortLog(stale_line);
          }
        }
        if (mask && !tw2_alpha_mask) {
          // Apply the discovered mask on this bind regardless of registration; registration
          // evicts the oldest record (ring) when the table is full, never blocks the mask.
          tw2_alpha_mask = true;
          AlphaMaskRecord *record = nullptr;
          if (tw2_alpha_mask_count.load(std::memory_order_relaxed) < 512)
            record = &tw2_alpha_masks[tw2_alpha_mask_count.fetch_add(1, std::memory_order_relaxed)];
          else
            record = &tw2_alpha_masks[tw2_alpha_mask_next.fetch_add(1, std::memory_order_relaxed) % 512];
          *record = AlphaMaskRecord{texture_va, data, bw, bh, tw2_bind_format};
          tw2_alpha_mask_mutated();  // work1000: memo answers predate the insert
          char mask_line[220];
          std::snprintf(mask_line, sizeof(mask_line),
                        "texture alpha mask: va %08X data %08X %ux%u colour half zero, alpha-only; view "
                        "swizzle AAAA only with tw2-alpha-mask-rgb.txt opt-in (default identity) frame %llu",
                        texture_va, data, bw, bh, (unsigned long long)g_frame);
          TW2_PortLog(mask_line);
        }
        if ((!probe || probe->attempts == 1) && bc3_said.fetch_add(1, std::memory_order_relaxed) < 64) {
          char line[512];
          std::snprintf(line, sizeof(line),
                        "texture bc3 halves: va %08X %ux%u swizzle %03X endian %u sign %u%u%u%u tiled %d "
                        "alpha_half_nonzero %u/%u colour_half_nonzero %u/%u alpha_endpoints_max %u "
                        "device_swizzle %03X device_format %u frame %llu verdict %s colour_ep_zero %u "
                        "decoded_mean %.1f,%.1f,%.1f,%.1f",
                        texture_va, bw, bh, fetch.Swizzle(), fetch.Endian(), u32(fetch.Sign(0)),
                        u32(fetch.Sign(1)), u32(fetch.Sign(2)), u32(fetch.Sign(3)), fetch.Tiled() ? 1 : 0,
                        alpha_half, sampled_blocks, colour_half, sampled_blocks, alpha_ep_max,
                        device_fetch.Swizzle(), u32(device_fetch.Format()), (unsigned long long)g_frame,
                        Bc3AtlasVerdictName(rep.verdict), rep.colour_ep_zero, rep.mean_r, rep.mean_g,
                        rep.mean_b, rep.mean_a);
          TW2_PortLog(line);
        }
      }
    }
  }
  if (const int adjust = fetch.ExpAdjust()) {
    tw2de::renut_gpu::CountExpAdjust(adjust);
    {
      // tw2de (2026-12-22): which binds carry an exponent adjust, and how much. The adjust is packed into the
      // texture word for 2D fetches (draw.cpp FillTextures); a negative one not applied brightens, never blacks.
      static std::atomic<unsigned> exp_said{0};
      static uint64_t exp_keys[16] = {};
      const uint64_t exp_key = (uint64_t(texture_va) << 8) | uint64_t(u32(adjust) & 0xFFu);
      bool exp_seen = false;
      for (uint64_t k : exp_keys)
        exp_seen |= k == exp_key;
      if (!exp_seen && exp_said.load(std::memory_order_relaxed) < 16) {
        exp_keys[exp_said.fetch_add(1, std::memory_order_relaxed)] = exp_key;
        u32 ew = 0, eh = 0, ed = 0;
        fetch.Size(ew, eh, ed);
        char line[220];
        std::snprintf(line, sizeof(line),
                      "exp adjust bind: va %08X adjust %d guest_format %u %ux%u data %08X endian %u swizzle %03X frame %llu",
                      texture_va, adjust, u32(fetch.Format()), ew, eh, data, fetch.Endian(), fetch.Swizzle(),
                      (unsigned long long)g_frame);
        TW2_PortLog(line);
      }
    }
    // tw2de (2026-12-20): does the guest write the frames it samples?
    //
    // The 23:32 run draws 15-17 draws a frame and presents full 1280x720 frames that are black, and the movie is
    // streaming the whole time. Two readings fit: the decoded frames never reach the texture, or they reach it and the
    // upload does not carry them. The binds that carry an exponent adjust are the movie's (586-1,676 a 10 s run), so
    // this samples the guest bytes behind exactly those textures, on the CPU: no GPU wait, no read-back, nothing that
    // can stall the render thread the way the frame read-back did. Changing hashes across binds mean the decoder is
    // writing frames and the fault is on the upload side; a hash that never moves means it writes nothing.
    // tw2de (2026-12-20): the address, the way the uploader builds it. The first version of this line read
    // fetch.BasePage() as an address; BasePage() is a 4 KiB page NUMBER, so it printed 0x0000D24C and hashed a
    // page-zero offset that is not the texture. The level's own layout is what Upload reads: page << 12 + offset,
    // and the tail flag says the level sits inside a packed mip tail rather than at the base.
    static std::atomic<unsigned> sampled{0};
    const unsigned seen = sampled.fetch_add(1, std::memory_order_relaxed);
    if (seen < 12 || seen % 600 == 0) {
      uint64_t hash = 1469598103934665603ull;
      uint32_t nonz = 0, first = 0, second = 0, span = 0;
      // data is a GPU physical address: read it the way the uploader does, not through virtual translation.
      const auto *p = data >= 0x1000u ? GuestPhysicalPtr<const uint8_t>(data) : nullptr;
      if (p != nullptr) {
        // tw2de (batch 2a D1): four rows spread over the whole extent (quarters), not the top four:
        // naming an ExpAdjust texture "the movie" because its top rows are dark poisoned the globals.
        uint32_t row = level.pitch_texels * 4u;
        if (row < 64u || row > 16384u)
          row = 1024u;
        uint64_t extent = level.slice_bytes;
        if (!extent)
          extent = uint64_t(level.pitch_texels) * 4u * std::max<uint32_t>(level.height, 1u);
        span = row * 4u;
        for (uint32_t q = 0; q < 4; ++q) {
          uint64_t at = extent * q / 4;
          if (at + row > extent)
            at = extent > row ? extent - row : 0;
          const uint64_t n = std::min<uint64_t>(row, extent > at ? extent - at : 0);
          for (uint64_t i = 0; i < n; i += 64) {
            hash = (hash ^ p[at + i]) * 1099511628211ull;
            if (p[at + i] != 0)
              ++nonz;
          }
        }
        first = p[0];
        second = extent > 64 ? p[64] : 0;
      }
      // tw2de (2026-12-20): name the texture the draw hooks drop. The 04:57 run dropped 24,000 draws - five four-vertex
      // quads a frame - because the rule was "carries an exponent adjust", and the movie is only one of them. This is
      // the exact one: the fetch the bind found empty. A texture that later holds data stops being named.
      if (p != nullptr && nonz == 0) {
        tw2de::renut_gpu::NoteEmptyMovieTexture(texture_va);
        uint32_t mw = 0, mh = 0, md = 0;
        fetch.Size(mw, mh, md);
        (void)mw;
        (void)md;
        g_movie_data.store(data, std::memory_order_relaxed);
        g_movie_pitch.store(level.pitch_texels, std::memory_order_relaxed);
        g_movie_height.store(mh, std::memory_order_relaxed);
        g_movie_va.store(texture_va, std::memory_order_relaxed);
        // tw2de (2026-12-24, movie gate): this bind IS the movie, even though
        // identification above ran before it was named. Without this the
        // naming object never got movie=true on its non-alias path, so a
        // later resolve into it did not re-arm the re-upload gate.
        tw2_is_movie = true;
      }
      char line[260];
      std::snprintf(line, sizeof(line),
                    "movie texture bytes: bind %u va %08X page %05X off %X tail %u pitch %u -> data %08X, %s, hash "
                    "%016llX, %u non-zero of %u, first %02X %02X",
                    seen, texture_va, level.page, level.offset, level.in_tail ? 1u : 0u, level.pitch_texels, data,
                    p != nullptr ? "readable" : "NOT a guest pointer", static_cast<unsigned long long>(hash), nonz,
                    span ? (span + 63u) / 64u : 0u, first, second);
      TW2_PortLog(line);
    }
  }
  HostTexture *resolved = ResolvedAlias(texture_va, fetch, desc);
  // Instinct 634 (log only, no behaviour change): record every alias
  // hit once per (sampled VA, destination VA, PS, written_frame) tuple,
  // capped at 256 lines, so one log names any texture served a stale
  // or wrong destination and its age. Age 0 everywhere = alias innocent.
  if (resolved) {
    struct AliasHit { u32 sampled_va, dest_va; u64 ps; u64 written_frame; };
    static AliasHit hits[512];
    static u32 hit_count = 0;
    static std::atomic<unsigned> hit_lines{0};
    const u64 written = resolved->written_frame;
    bool seen = false;
    for (u32 i = 0; i < hit_count; ++i)
      if (hits[i].sampled_va == texture_va && hits[i].dest_va == resolved->guest_va &&
          hits[i].ps == ps_hash && hits[i].written_frame == written) { seen = true; break; }
    if (!seen && hit_count < 512) {
      hits[hit_count] = AliasHit{texture_va, resolved->guest_va, ps_hash, written};
      ++hit_count;
      const unsigned n = hit_lines.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= 256) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[alias-hit] va %08X served destination %08X ps %016llX written_frame %llu "
                      "frame %llu age %llu",
                      texture_va, resolved->guest_va, (unsigned long long)ps_hash,
                      (unsigned long long)written, (unsigned long long)g_frame,
                      (unsigned long long)(written && g_frame >= written ? g_frame - written
                                                                          : ~0ull));  // 653: ~0 = never written, not age 0
        TW2_PortLog(line);
      }
    }
  }
  // Batch 6 G10: a guest write over the destination's extent after its last
  // resolve (store cards, proven interval armed there) means the guest bytes
  // are newer than the GPU copy: drop the alias and fall through to the
  // normal guest upload instead of sampling the stale resolve forever. The
  // frame gate (written more than a frame ago) keeps a same-kick
  // post-resolve write - and the menu composite, resolved every frame -
  // from uploading guest bytes over the live resolve; the movie keeps its
  // own byte-verified path. Once per frame per destination.
  if (resolved && !tw2_is_movie && resolved->written_frame &&
      g_frame > resolved->written_frame + 1 &&
      resolved->alias_proven_interval != UINT64_MAX && resolved->sample_known &&
      resolved->alias_checked_frame != g_frame) {
    resolved->alias_checked_frame = g_frame;
    if (!ExtentClean(*resolved, resolved->alias_proven_interval)) {
      static std::atomic<uint64_t> invalidated{0};
      const uint64_t n = invalidated.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= 16 || n % 600 == 0) {
        char line[280];
        std::snprintf(line, sizeof(line),
                      "alias invalidated by guest write: va %08X resolved %08X written_frame %llu "
                      "frame %llu (guest bytes re-uploaded, %llu invalidations so far)",
                      texture_va, resolved->guest_va,
                      static_cast<unsigned long long>(resolved->written_frame),
                      static_cast<unsigned long long>(g_frame),
                      static_cast<unsigned long long>(n));
        TW2_PortLog(line);
      }
      auto it = g_resolve_targets.find(fetch.BasePage());
      if (it != g_resolve_targets.end() && it->second == resolved)
        g_resolve_targets.erase(it);
      ++g_texture_epoch;
      resolved = nullptr;  // fall through to the guest upload below
    }
  }
  if (resolved) {
    {
      // tw2de (2026-12-22, black menu): an atlas that switches to sampling a resolve destination never reaches
      // the refresh below again; say so (capped). The format/mip guard closes the ResolvedAlias footprint
      // question for free if it never prints.
      static std::atomic<unsigned> alias_said{0};
      if (alias_said.fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[300];
        std::snprintf(line, sizeof(line),
                      "texture alias: va %08X samples resolve destination %08X resolves %llu %ux%u host_format %u "
                      "info_host %u mips %u frame %llu",
                      texture_va, resolved->guest_va, (unsigned long long)resolved->resolves, resolved->width,
                      resolved->height, u32(resolved->host_format), u32(resolved->info.host), resolved->mip_levels,
                      (unsigned long long)g_frame);
        TW2_PortLog(line);
      }
      if (resolved->info.host != resolved->host_format || resolved->mip_levels != 1) {
        static std::atomic<unsigned> guard_said{0};
        if (guard_said.fetch_add(1, std::memory_order_relaxed) < 8) {
          char line[300];
          std::snprintf(line, sizeof(line),
                        "texture alias guard: va %08X resolved %08X info_host %u host_format %u mips %u",
                        texture_va, resolved->guest_va, u32(resolved->info.host), u32(resolved->host_format),
                        resolved->mip_levels);
          TW2_PortLog(line);
        }
      }
    }
    // tw2de (build 616 swizzle census): log-only. Before the movie-child
    // early return below, so every 1280x672 alias bind is censused once per
    // distinct tuple (memo/chain-reuse hits in draw.cpp do not reach here,
    // but a different bind swizzle changes the memo key, so a permuted
    // lighting bind cannot hide behind an earlier bind of the same VA).
    if (resolved->width == 1280 && resolved->height == 672) {
      const bool tw2_no_alpha_mask_rgb_census = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();
      const u32 census_eff_swizzle =
          tw2_alpha_mask && !tw2_no_alpha_mask_rgb_census ? 0x6DBu : swizzle;
      LogSwizzleAliasBind(texture_va, resolved->guest_va, u32(fetch.Format()),
                          u32(resolved->guest_format), swizzle, census_eff_swizzle,
                          resolved->view_swizzle, resolved->view_swap_red_blue, ps_hash, 0);
    }
    // tw2de (2026-12-20): the movie texture aliases a resolve destination, so this branch takes the GPU copy and the
    // block further down (which drops gpu_written and uploads from guest memory) is never reached - the 21:4x run
    // logged no invalidation at all. With a fresh picture, the guest bytes are uploaded into this very texture instead,
    // so the quad samples what the fill wrote.
    // tw2de (2026-12-21): or when the decoder has produced a picture this texture has not been given yet: the fill
    // runs once per picture, so a second object over the same surface (or a bind of the first one after the fill) would
    // otherwise keep the copy it already had.
    const uint64_t newest = TW2_UsmPictureSeq != nullptr ? TW2_UsmPictureSeq() : 0;
    // tw2de (2026-12-22, black menu): the movie is identified by data as well as by VA, so a bind of the
    // resolve destination itself (44CE2710, whose data is the movie's) counts as the movie. On every new
    // picture this branch then uploaded the guest bytes over the just-resolved scene - and the guest bytes
    // are zero (the fill reports filled 0, sampled 0/320 non-zero), so the composite's source was blackened
    // every frame. Only upload when the fill actually wrote, or the guest bytes sampled here hold a picture;
    // otherwise keep what the resolve wrote.
    // tw2de (2026-12-23, black menu): never trust tw2_filled. The 0987629 run proved the fill claims a
    // picture while the guest extent stays all zero, and trusting it uploaded zeros over the resolved
    // scene 4 times. The bytes decide, in both movie paths.
    bool tw2_guest_picture = false;
    if (tw2_is_movie && newest != 0 && newest != resolved->movie_seq) {
      const auto *gp = data >= 0x1000u ? GuestPhysicalPtr<const uint8_t>(data) : nullptr;
      // Batch 2a D1: sampled across the full height, not the top 64 rows (letterbox false-zero).
      tw2_guest_picture = GuestPictureNonzero(gp, level);
      if (!tw2_guest_picture) {
        // Batch 2a D1: do not consume the seq on a zero sample until the retry budget runs out: a
        // fill landing after this check, with the seq then stopped (paused/held last frame), was
        // black forever. Retries re-sample on the next binds; the resolved picture is kept meanwhile.
        const bool exhausted = MovieSeqZeroRetryExhausted(*resolved, newest);
        static std::atomic<uint64_t> skipped{0};
        const uint64_t n = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 6 || n % 600 == 0 || exhausted) {
          char line[320];
          std::snprintf(line, sizeof(line),
                        "movie alias upload skipped: va %08X resolved %08X guest bytes zero filled %d, "
                        "keeping the resolved picture (%llu skips, frame %llu, picture %llu, retry %u%s)",
                        texture_va, resolved->guest_va, tw2_filled ? 1 : 0, (unsigned long long)n,
                        (unsigned long long)g_frame, (unsigned long long)newest, resolved->movie_seq_retries,
                        exhausted ? ", movie seq given up" : "");
          TW2_PortLog(line);
        }
        if (exhausted)
          resolved->movie_seq = newest;
      }
    }
    // tw2de (2026-12-24, dedicated movie upload image): the picture
    // uploads into the owner's dedicated child, never into the resolve
    // image itself, and this bind samples the child. The owner's
    // gpu_written is no longer toggled around an upload. A bind whose
    // seq the child already holds (exp variant, second VA) samples the
    // child too: the owner image holds resolve content now, not the
    // picture. Failure falls through to the owner binding below with
    // movie_seq unconsumed; zero guest bytes never reach here (the
    // retry/keep-resolved block above is unchanged).
    if (tw2_is_movie && newest != 0 &&
        (tw2_guest_picture || newest == resolved->movie_seq)) {
      const bool tw2_no_alpha_mask_rgb_child = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();  // AAAA escape default OFF (571 picture), opt-in
      const u32 child_swizzle =
          tw2_alpha_mask && !tw2_no_alpha_mask_rgb_child ? 0x6DBu : swizzle;
      const int child_bound = BindMovieUploadLocked(*resolved, fetch, child_swizzle, newest,
                                                    true, fx, binding);
      if (child_bound) {
        if (child_bound == 2) {
          // tw2de (2026-12-21): the guest's own frame is drawing the decoded movie.
          tw2de::renut_gpu::NoteGuestMovieDraw();
          const uint64_t ticket = tw2de::renut_gpu::NoteMovieOrder();
          static std::atomic<unsigned> said{0};
          const unsigned upload_n = said.fetch_add(1, std::memory_order_relaxed) + 1;
          if (upload_n <= 6 || upload_n % 600 == 0) {
            char line[240];
            std::snprintf(line, sizeof(line),
                          "movie surface uploaded #%u: dedicated child of resolved va %08X now holds "
                          "the guest bytes (owner %p child slot %u) op %llu frame %llu, picture %llu, "
                          "fill %d",
                          upload_n, texture_va, static_cast<void *>(resolved), binding.slot,
                          static_cast<unsigned long long>(ticket),
                          static_cast<unsigned long long>(g_frame),
                          static_cast<unsigned long long>(newest), tw2_filled ? 1 : 0);
            TW2_PortLog(line);
          }
        }
        if (resolved->la_dead || resolved->la_watch)
          LookAheadUsedLocked(*resolved);
        return binding;
      }
    }
    // tw2de (2026-12-20): the movie surface may be sampled from a host resource made before the fill - the hash then
    // moves while the screen stays black and the shader gets the blame. One line says which it is.
    if (tw2_is_movie) {
      // tw2de (2026-12-21): marked on every bind, not only on the one that uploaded: the binds that follow must hash the
      // guest bytes rather than trust the store cards, or the object keeps the empty copy it was made with.
      resolved->movie = true;
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[240];
        std::snprintf(line, sizeof(line),
                      "movie surface resolve: va %08X host %p format %d %ux%u gpu_written %d written_frame %llu frame "
                      "%llu filled %d",
                      texture_va, static_cast<void *>(resolved), int(resolved->guest_format), resolved->width,
                      resolved->height, resolved->gpu_written ? 1 : 0,
                      static_cast<unsigned long long>(resolved->written_frame),
                      static_cast<unsigned long long>(g_frame), tw2_filled ? 1 : 0);
        TW2_PortLog(line);
      }
    }
    resolved->used_frame = g_frame;
    if (resolved->words)
      tw2de::renut_gpu::CountDepthFloatSampled();  // tw2de (2026-10-18): a depth resolve's float target sampled
    TransitionTextureLocked(resolved, plume::RenderTextureLayout::SHADER_READ);
    if (fx) {
      fx->transition[0] = resolved;
      fx->float_sampled = resolved->words != nullptr;
    }
    binding.dimension = resolved->dimension;
    binding.empty_upload = resolved->empty_upload;
    binding.gpu_written = resolved->gpu_written;
    binding.census_gen = resolved->content_hash ^ (resolved->resolves * 0x9E3779B97F4A7C15ull);
    {
      const bool tw2_no_alpha_mask_rgb_a = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();  // AAAA escape default OFF (571 picture), opt-in
      const u32 alias_swizzle = tw2_alpha_mask && !tw2_no_alpha_mask_rgb_a ? 0x6DBu : swizzle;
      binding.eff_swizzle = alias_swizzle;
      binding.slot = SlotForSwizzle(*resolved, alias_swizzle);
    }
    if (resolved->la_dead || resolved->la_watch)
      LookAheadUsedLocked(*resolved);  // TW2 (2026-11-14, tw2de_lookahead)
    // tw2de (2026-10-19, tw2de_deko3d_depth_handover): its content where it is.
    if (resolved->handed_from || resolved->held_current) {
      const bool tw2_no_alpha_mask_rgb_ah = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();  // AAAA escape default OFF (571 picture), opt-in
      const u32 handed_alias_swizzle = tw2_alpha_mask && !tw2_no_alpha_mask_rgb_ah ? 0x6DBu : swizzle;
      const uint32_t handed = DepthHandOverSlotLocked(
          *resolved, SwizzleMapping(handed_alias_swizzle, resolved->view_swap_red_blue, resolved->host_format), fx);
      if (handed != UINT32_MAX)
        binding.slot = handed;
    }
    binding.stacked = resolved->stacked;
    binding.scale = resolved->scale;
    binding.lod_scale = resolved->extra_levels ? resolved->scale : RenderScale{};
    binding.drs_code = resolved->drs_code;  // tw2de (2026-11-07, dynamic resolution)
    if (tw2_is_movie)
      NoteMovieBindingSource(*resolved, false);  // tw2de (2026-12-24): owner sampled
    LogPointRtBind(texture_va, device_fetch, *resolved, ps_hash, fetch_slot, "alias");
    return binding;
  }
  auto &slot = TextureSlot(texture_va);
  TexWhy why = kWhyNew;  // tw2de (2026-11-05, [texburst]): why a host texture is made below
  // A resolve destination sampled through a fetch constant that differs from
  // its header only in fields that leave the data alone (the mip range, say)
  // keeps what the resolve wrote.
  // tw2de (2026-12-26, black gameplay): the same widening as ResolvedAlias
  // for the destination's own header sampled through another colour view
  // (format/endian/size dword differ, same page and texel size, resolved
  // within the last few frames): retiring it here destroyed the only copy
  // of the resolved picture and re-uploaded guest zeros in its place.
  const bool slot_alias_keep =
      slot && slot->gpu_written &&
      (SameData(slot->desc, desc) ||
       ((slot->desc[1] >> 12) == fetch.BasePage() && slot->width == tw2_bind_w &&
        slot->height == tw2_bind_h && !slot->words && !fetch.Stacked() &&
        fetch.Format() != GpuTextureFormat::Fmt24_8 &&
        fetch.Format() != GpuTextureFormat::Fmt24_8_Float &&
        slot->guest_format != GpuTextureFormat::Fmt24_8 &&
        slot->guest_format != GpuTextureFormat::Fmt24_8_Float &&
        FormatBitsPerPixel(fetch.Format()) != 0 &&
        FormatBitsPerPixel(fetch.Format()) == FormatBitsPerPixel(slot->guest_format) &&
        slot->written_frame != 0 && g_frame >= slot->written_frame &&
        g_frame - slot->written_frame <= 3));
  if (slot && std::memcmp(slot->desc, desc, sizeof(desc)) != 0 && !slot_alias_keep) {
    // tw2de (2026-10-18, the one-frame colour flashes): a texture only the GPU has the content of, thrown away for a
    // fetch constant that reads the memory otherwise; the new one is filled from guest memory, which the resolve never
    // wrote (zero: green through the game's colour encoding on deko3d; stale on Vulkan).
    if (slot->gpu_written) {
      static uint32_t logged = 0;
      if (logged++ < 64)
        RGPU_WARN("[flash] frame {}: resolve destination {:08X} ({}x{} fmt {}) dropped for a fetch of other data "
                  "(desc {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} -> {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})",
                  g_frame, texture_va, slot->width, slot->height, u32(slot->guest_format), slot->desc[0],
                  slot->desc[1], slot->desc[2], slot->desc[3], slot->desc[4], slot->desc[5], desc[0], desc[1], desc[2],
                  desc[3], desc[4], desc[5]);
    }
    if (Parkable(*slot)) {
      ParkLocked(texture_va, slot);  // tw2de (2026-11-05): its content may come back
    } else {
      Retire(*slot);
      slot.reset();
    }
    why = kWhyDesc;
  }
  // What a depth resolve wrote to the memory (only the GPU has it), which is
  // at the resolve's scale; guest data is at the guest size.
  HostTexture *depth_source = !(slot && slot->gpu_written) ? DepthWordsSource(fetch) : nullptr;
  if (depth_source) {
    EnsureDepthWordsLocked(*depth_source);  // tw2de (tw2de_renut_depth_words_lazy)
    if (fx)
      fx->depth_source = true;  // tw2de (2026-10-19, render-thread proposal 3)
  }
  CompositePart composite[8];
  const uint32_t composite_count =
      depth_source || (slot && slot->gpu_written) ? 0 : ResolveComposite(texture_va, fetch, composite, 8);
  const RenderScale scale =
      depth_source ? depth_source->scale : composite_count ? composite[0].dest->scale : RenderScale{};
  if (slot && !slot->gpu_written && slot->scale != scale) {
    Retire(*slot);
    slot.reset();
    why = kWhyScale;
  }
  if (!slot) {
    // tw2de (2026-10-18, the colour flashes): memory a resolve wrote, sampled as other data than the resolve's
    // (ResolvedAlias said no) and not as its depth words: this texture is made from guest memory, which only has what
    // the CPU wrote there.
    if (!depth_source) {
      auto it = g_resolve_targets.find(fetch.BasePage());
      if (it != g_resolve_targets.end() && it->second && it->second->texture) {
        static uint32_t logged = 0;
        const HostTexture &r = *it->second;
        if (logged++ < 64)
          RGPU_WARN("[flash] frame {}: texture {:08X} (format {}) made from guest memory over resolve destination "
                    "{:08X} ({}x{} format {}; desc {:08X} {:08X} {:08X} vs {:08X} {:08X} {:08X})",
                    g_frame, texture_va, u32(fetch.Format()), r.guest_va, r.width, r.height, u32(r.guest_format),
                    r.desc[1], r.desc[2], r.desc[5], desc[1], desc[2], desc[5]);
      }
    }
    slot = std::make_unique<HostTexture>();
    slot->guest_va = texture_va;
    std::memcpy(slot->desc, desc, sizeof(desc));
    // tw2de (diagnostic, the blocky world and scrambled character textures): every kind of texture once, as
    // the fetch describes it, so a log shows which layouts the game uses.
    {
      static std::unordered_map<uint64_t, uint32_t> kinds;
      u32 w, h, d;
      fetch.Size(w, h, d);
      const u32 mips = fetch.MaxMipLevel() - std::min(fetch.MinMipLevel(), fetch.MaxMipLevel()) + 1;
      const uint64_t kind = uint64_t(fetch.Format()) | uint64_t(fetch.Dimension()) << 8 |
                            uint64_t(fetch.Tiled()) << 10 | uint64_t(fetch.PackedMips()) << 11 |
                            uint64_t(fetch.Endian()) << 12 | uint64_t(fetch.Stacked()) << 14 |
                            uint64_t(mips > 1) << 15 | uint64_t(fetch.PitchTexels() != ((w + 31) & ~31u)) << 16 |
                            uint64_t(fetch.MipPage() != 0) << 17 | uint64_t(fetch.Sign(0)) << 18 |
                            uint64_t(fetch.Swizzle()) << 20;
      if (kinds[kind]++ == 0 && kinds.size() <= 200 && REXCVAR_GET(tw2de_diag_log))
        RGPU_INFO("[tw2de] texture kind {}: {:08X} format {} dim {} {}x{}x{} pitch {} tiled {} packed {} endian {} "
                  "stacked {} mips {}-{} mip page {:05X} base {:05X} sign {} swizzle {:03X} exp {}",
                  kinds.size(), texture_va, u32(fetch.Format()), u32(fetch.Dimension()), w, h, d,
                  fetch.PitchTexels(), fetch.Tiled(), fetch.PackedMips(), fetch.Endian(), fetch.Stacked(),
                  fetch.MinMipLevel(), fetch.MaxMipLevel(), fetch.MipPage(), fetch.BasePage(), u32(fetch.Sign(0)),
                  fetch.Swizzle(), fetch.ExpAdjust());
    }
    if (REXCVAR_GET(tw2de_diag_log)) {
      static uint32_t created = 0;
      if (created++ < 4000) {
        u32 pages[2] = {}, sizes[2] = {};
        TextureGuestExtent(fetch, pages, sizes);
        RGPU_INFO("[texnew] frame {}: texture {:08X} base {:05X} fmt {} bytes {:X} mips {:05X}+{:X}", g_frame, texture_va,
                  fetch.BasePage(), u32(fetch.Format()), sizes[0], pages[1], sizes[1]);
      }
    }
    if (why == kWhyNew) {
      if (auto it = g_tex_released.find(texture_va); it != g_tex_released.end()) {
        why = TexWhy(it->second);
        g_tex_released.erase(it);
      }
    }
    ++g_texburst.made[why];
    if (REXCVAR_GET(tw2de_diag_tex_made))  // TW2 (2026-11-13)
      TexMadeDiag(texture_va, fetch, why);
    const auto make_start = std::chrono::steady_clock::now();
    const bool made = Create(*slot, fetch, false, plume::RenderFormat::UNKNOWN, false, scale);
    g_texburst.make_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - make_start).count();
    if (!made) {
      // tw2de (2026-12-23, batch 2a D5): per-format capped logging (was a global 16-line cap, so a
      // format engaging after 16 other failures was invisible): first sight of each guest format,
      // then every 600th, with the count.
      static uint32_t format_counts[64] = {};
      const uint32_t fmt = u32(fetch.Format()) & 0x3F;
      const uint32_t n = ++format_counts[fmt];
      if (n == 1 || n % 600 == 0) {
        RGPU_WARN("Texture {:08X}: format {} {}x{}x{} not supported", texture_va,
                  u32(fetch.Format()), slot->width, slot->height, slot->depth);
        // tw2de (2026-12-20): and through the port logger, which is the only one that reaches the exported log.
        char line[240];
        std::snprintf(line, sizeof(line),
                      "texture format not supported: %08X format %u %ux%ux%u (binds %u, sampling black null)",
                      texture_va, u32(fetch.Format()), slot->width, slot->height, slot->depth, n);
        TW2_PortLog(line);
      }
      Retire(*slot);
      return binding;  // keep the entry so it is not retried every draw
    }
  }
  HostTexture &t = *slot;
  if (tw2de::renut_gpu::ResolveTraceOn() && t.gpu_written && t.trace_frame != g_frame) {
    t.trace_frame = g_frame;  // tw2de (package 28): tw2de_renut_diag_resolve_trace
    RGPU_INFO("[trace] sample resolved {:08X} ({}x{} levels {} fmt {})", texture_va, t.width, t.height,
              t.extra_levels ? 1 + t.extra_levels : 1, u32(t.host_format));
  }
  // One that could not be made is not marked used: it goes once idle, and the
  // next bind tries again (the bindless table may have room by then).
  if (!t.texture)
    return binding;
  t.used_frame = g_frame;
  // work1030b: diagnostic only, default OFF (see Tw2TextureFactsOn
  // at the top of this file); the counter prices the memo-miss
  // binds it no longer rides.
  if (!Tw2TextureFactsOn()) {
    if ((++g_texfacts1030_skipped & 0x3FFFF) == 1) {
      char line[160];
      std::snprintf(line, sizeof(line),
                    "[texfacts1030] probe OFF, %llu memo-miss binds skipped "
                    "(opt in: tw2-texture-facts.txt, restart)",
                    g_texfacts1030_skipped);
      TW2_PortLog(line);
    }
  } else
  // tw2de (2026-12-22): what the port knows about this texture, for the draw probe.
  //
  // The menu frame carries the background and nothing else, and the UI draws are recorded and resolved like any
  // other, so the suspect is the picture they sample: an atlas that was never resolved into and never uploaded
  // draws as nothing under alpha blending. Sixteen bytes read every 256 across the first row say whether the guest
  // memory behind it holds anything at all, and the counters say whether anything ever wrote it.
  {
    uint32_t nonzero = 0, samples = 0, virt_nonzero = 0;
    if (tw2_bind_data >= 0x1000u) {
      // tw2_bind_data is a GPU physical address; the uploader reads GuestPhysicalPtr. The old probe read it
      // through virtual translation, so nonzero 0/16 may have been about other memory entirely. Both counts
      // are logged once per texture so the aliasing question is settled on record.
      const auto *bytes = GuestPhysicalPtr<const uint8_t>(tw2_bind_data);
      const auto *virt = GuestPtr<const uint8_t>(tw2_bind_data);
      const uint32_t span = 4096u;
      for (uint32_t i = 0; i < span; i += 256u, ++samples) {
        if (bytes[i] != 0)
          ++nonzero;
        if (virt != nullptr && virt[i] != 0)
          ++virt_nonzero;
      }
    }
    tw2de::renut_gpu::NoteTextureBound(texture_va, tw2_bind_data, nonzero, samples, t.resolves, t.written_frame,
                                       t.uploaded, t.gpu_written);
    // tw2de (2026-12-22): printed here, at the bind, and not at the draw that asks for it: the draw line runs on the
    // guest thread before the render thread has bound anything, so a lookup from there always missed and the log
    // carried no texture facts at all. Once per texture, the first forty-eight.
    static std::unordered_map<uint32_t, uint32_t> facts_seen;
    if (facts_seen.size() < 48 && facts_seen.emplace(texture_va, 0).second) {
      char line[512];
      std::snprintf(line, sizeof(line),
                    "texture facts: %08X data %08X nonzero %u/%u virt_nonzero %u resolves %llu written_frame %llu "
                    "uploaded %d gpu_written %d empty_upload %d content %016llX %ux%u format %u guest_format %u "
                    "tiled %d pitch %u exp %d mips %u frame %llu",
                    texture_va, tw2_bind_data, nonzero, samples, virt_nonzero, (unsigned long long)t.resolves,
                    (unsigned long long)t.written_frame, int(t.uploaded), int(t.gpu_written), int(t.empty_upload),
                    (unsigned long long)t.content_hash, t.width, t.height, u32(t.host_format),
                    u32(fetch.Format()), int(fetch.Tiled()), fetch.PitchTexels(), fetch.ExpAdjust(), t.mip_levels,
                    (unsigned long long)g_frame);
      TW2_PortLog(line);
    }
  }

  // tw2de (2026-12-24, movie gate): mark the object on EVERY movie bind,
  // before any early return below (depth words, parked swap), not only at
  // the end of the bind or on the alias path. A resolve into an object
  // whose flag was never set did not re-arm movie_seq, so the held picture
  // was never re-uploaded over the resolve.
  if (tw2_is_movie)
    t.movie = true;
  // tw2de (2026-12-24, dedicated movie upload image): a movie bind of
  // the resolve destination itself samples the dedicated child, early
  // return, exactly as the alias path does. Only when this object is
  // the render target: a plain guest texture over the movie surface
  // (!render_target) keeps the untouched path below, uploading into
  // itself. Zero guest bytes fall through to the invalidation block
  // below (retry budget / keep-resolved unchanged); child failure
  // falls through with movie_seq unconsumed and the invalidation
  // skipped, so the owner binding at the end samples the resolve
  // content and the next bind retries the child.
  bool movie_child_fallback = false;
  if (tw2_is_movie && t.render_target && tw2_movie_seq != 0) {
    const bool seq_new = tw2_movie_seq != t.movie_seq;
    bool picture = true;
    if (seq_new) {
      const auto *gp = tw2_bind_data >= 0x1000u ? GuestPhysicalPtr<const uint8_t>(tw2_bind_data)
                                                 : nullptr;
      picture = GuestPictureNonzero(gp, level);
    }
    if (picture) {
      const bool tw2_no_alpha_mask_rgb_child2 = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();  // AAAA escape default OFF (571 picture), opt-in
      const u32 child_swizzle =
          tw2_alpha_mask && !tw2_no_alpha_mask_rgb_child2 ? 0x6DBu : swizzle;
      const int child_bound = BindMovieUploadLocked(t, fetch, child_swizzle, tw2_movie_seq,
                                                    false, fx, binding);
      if (child_bound) {
        tw2de::renut_gpu::NoteGuestMovieDraw();
        if (t.la_dead || t.la_watch)
          LookAheadUsedLocked(t);
        return binding;
      }
      movie_child_fallback = seq_new;
    }
  }
  // tw2de (2026-12-20): the movie surface arrives here GPU-written, so the bind would sample the GPU copy and never
  // look at the guest bytes the fill just wrote. Dropped once per filled picture, so the refresh below uploads them;
  // the resolve marks it again and the next picture drops it again.
  if (tw2_is_movie && !movie_child_fallback && tw2_movie_seq != 0 &&
      tw2_movie_seq != t.movie_seq) {
    // tw2de (2026-12-23, black menu): byte-verify here too. Clearing gpu_written on the fill's word alone
    // (0987629: fill claimed colour, extent all zero) throws away the resolved picture for an upload of
    // zeros, and consuming movie_seq here starved the alias guard. Zero bytes: keep the resolved picture,
    // say so capped. Batch 2a D1: sampled across the full height, and the seq is consumed on zero only
    // when the retry budget runs out (a late fill with a stopped seq was black forever).
    const auto *gp = tw2_bind_data >= 0x1000u ? GuestPhysicalPtr<const uint8_t>(tw2_bind_data) : nullptr;
    const bool bytes_nonzero = GuestPictureNonzero(gp, level);
    static std::atomic<unsigned> said{0};
    if (bytes_nonzero) {
      t.movie_seq = tw2_movie_seq;
      t.movie_seq_retries = 0;
      if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[220];
        std::snprintf(line, sizeof(line),
                      "movie surface invalidated: va %08X filled %d bytes nonzero, gpu_written cleared "
                      "frame %llu picture %llu",
                      texture_va, tw2_filled ? 1 : 0, (unsigned long long)g_frame,
                      (unsigned long long)tw2_movie_seq);
        TW2_PortLog(line);
      }
      t.gpu_written = false;
      t.uploaded = false;  // tw2de: force the upload, as the alias path does (hash gate could skip it)
      t.content_hash = 0;
      t.checked_frame = ~0ull;
    } else {
      const bool exhausted = MovieSeqZeroRetryExhausted(t, tw2_movie_seq);
      if (exhausted)
        t.movie_seq = tw2_movie_seq;
      static std::atomic<unsigned> skipped{0};
      if (skipped.fetch_add(1, std::memory_order_relaxed) < 8 || exhausted) {
        char line[280];
        std::snprintf(line, sizeof(line),
                      "movie invalidation skipped: va %08X filled %d guest bytes zero, keeping the "
                      "resolved picture frame %llu picture %llu retry %u%s",
                      texture_va, tw2_filled ? 1 : 0, (unsigned long long)g_frame,
                      (unsigned long long)tw2_movie_seq, t.movie_seq_retries,
                      exhausted ? ", movie seq given up" : "");
        TW2_PortLog(line);
      }
    }
  }

  // tw2de (2026-12-22): a texture the port has never written, whose guest memory holds a picture.
  //
  // Nothing has resolved into it and nothing has uploaded it, so its host copy is whatever the driver handed back -
  // on Vulkan an uninitialised image, which samples as black or as nothing at all. The guest memory behind it is
  // where the game actually put the picture, so this asks the refresh below to upload it: the same two fields the
  // movie's own invalidate sets, for the same reason. A UI atlas that is sampled but never written draws as nothing
  // under alpha blending, and an empty menu with a live background is what that looks like on the screen.
  if (t.resolves == 0 && !t.uploaded && tw2_bind_data >= 0x1000u) {
    bool has_content = false;
    if (const auto *bytes = GuestPhysicalPtr<const uint8_t>(tw2_bind_data)) {
      for (uint32_t i = 0; i < 4096u && !has_content; i += 64)
        has_content = bytes[i] != 0;
    }
    if (has_content) {
      t.gpu_written = false;
      t.checked_frame = ~0ull;
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "texture unwritten: %08X has data at %08X and no resolve or upload behind it; uploading it",
                      texture_va, tw2_bind_data);
        TW2_PortLog(line);
      }
    }
  }

  if (depth_source && !t.gpu_written) {
    // tw2de (tw2de_gpu_depth_words_view, package 28): the resolve's words themselves, not a copy.
    if (const uint32_t words_slot = WordsViewSlot(t, *depth_source, swizzle); words_slot != UINT32_MAX) {
      t.copied_resolve = 0;  // its own texture has not got them: copied in full if the view is not used later
      TransitionTextureLocked(depth_source->words.get(), plume::RenderTextureLayout::SHADER_READ);
      tw2de::renut_gpu::CountDepthWords(true);
      if (fx) {
        fx->transition[0] = depth_source->words.get();
        fx->words_viewed = true;
      }
      if (tw2de::renut_gpu::ResolveTraceOn() && t.trace_frame != g_frame) {
        t.trace_frame = g_frame;  // tw2de (2026-10-19): which resolves' words are read, by the view
        RGPU_INFO("[trace] sample depth words (view) {:08X} ({}x{}) from the resolve of {:08X}", texture_va, t.width,
                  t.height, depth_source->guest_va);
      }
      binding.dimension = t.dimension;
      binding.eff_swizzle = swizzle;
      binding.empty_upload = t.empty_upload;
      binding.gpu_written = t.gpu_written;
      binding.census_gen = t.content_hash ^ (t.resolves * 0x9E3779B97F4A7C15ull);
      binding.slot = words_slot;
      // tw2de (build 616 swizzle census): a 1280x672 depth destination
      // sampled as its words, same line shape (path 2).
      if (depth_source->width == 1280 && depth_source->height == 672)
        LogSwizzleAliasBind(texture_va, depth_source->guest_va, u32(fetch.Format()),
                            u32(depth_source->guest_format), swizzle, swizzle,
                            depth_source->view_swizzle, depth_source->view_swap_red_blue, ps_hash, 2);
      binding.stacked = false;
      binding.scale = t.scale;
      binding.lod_scale = RenderScale{};
      binding.drs_code = depth_source->drs_code;  // tw2de (2026-11-07, dynamic resolution)
      if (tw2_is_movie)
        NoteMovieBindingSource(t, false);  // tw2de (2026-12-24): owner sampled
      return binding;
    }
    tw2de::renut_gpu::CountDepthWords(false);
    if (tw2de::renut_gpu::ResolveTraceOn() && t.trace_frame != g_frame) {
      t.trace_frame = g_frame;  // tw2de (2026-10-18): which header samples a depth resolve's words
      RGPU_INFO("[trace] sample depth words {:08X} ({}x{}) from the resolve of {:08X}", texture_va, t.width, t.height,
                depth_source->guest_va);
    }
    CopyDepthWords(t, *depth_source);
  } else if (!t.gpu_written && (t.checked_frame != g_frame || composite_count)) {
    bool composite_suppressed_upload = false;  // batch 2a D2, below
    if (t.checked_frame != g_frame) {
      t.checked_frame = g_frame;
      if (!fetch.Tiled()) {
        RefreshLinearLocked(t, fetch);
      } else if (composite_count && !t.composite_incomplete &&
                 CompositeCoversAll(fetch, t, composite, composite_count)) {
        // tw2de: guest data is of the guest size; the parts are what counts. tw2de (2026-11-05, seen18): and at
        // the guest scale too when the parts cover every row of a one-level texture: the upload from guest memory
        // (which no resolve writes) was overwritten by the parts at once (CopyCompositeLocked below). Run acc7f3ca /
        // 941c2ca4: the shadow cascades' 1024x2048 24_8 texture over its resolve destinations, 7.4 ms of untiling on
        // the CPU at each area entry for nothing.
        // tw2de (2026-12-23, batch 2a D2): covers-all is now required at ANY scale (the old scale != 1
        // arm suppressed the upload even when the parts covered only some rows), and not when the last
        // copy was incomplete: a part skipped for format/scale left uploaded=true over an uninitialised
        // texture, black forever. Partial cover falls through to the guest upload, and the copy below
        // then lays the parts over it. If this bind's copy turns out incomplete, the reset after it
        // sends the next bind down the upload path.
        composite_suppressed_upload = true;
        t.uploaded = true;
        KnowGuestExtent(fetch, t);
        RecomputeEmptyUpload(t);
      } else if (ExportTextureOnGpuLocked(fetch)) {
        // tw2de (2026-10-27): its memory has pending memexport results (guest memory does not have them yet):
        // made from their windows on the GPU, and hashed as nothing so that the guest copy is uploaded once the
        // results are there (the cards then change and the hash is taken again).
        t.uploaded = Upload(t, fetch, false);
        KnowGuestExtent(fetch, t);
        RecomputeEmptyUpload(t);
        t.content_hash = 0;
        t.composite_copied = ~0ull;
        if (WatchedRangeLocked(fetch.BasePage() << 12, 4096))
          RGPU_INFO("[watch] frame {}: texture {:08X} made from memexport windows on the GPU", g_frame, texture_va);
      } else {
        // tw2de (2026-11-06, [texburst]): timed only with the frame timing diagnostic on.
        const bool timed = tw2de::frame_timing::On();
        const auto check_start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        uint64_t hash = CheckedHash(fetch, t, true);  // tw2de (2026-10-19, render-thread proposal 1)
        if (timed) {
          ++g_texburst.checks;
          g_texburst.check_ms +=
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - check_start).count();
        }
        // tw2de (tw2de_texture_full_hash): every byte hashed as well; a texture whose bytes changed while the
        // sampled hash stayed the same is logged and uploaded again.
        // tw2de (build617, checker band): the same check behind the device flag file tw2-full-hash.txt, scoped
        // to the textures CheckedHash does not already hash in full (extent over 256 KiB; at or under it the
        // small-texture path hashes every byte). A tiled texture over that size is checked by SampleHash's
        // ~1 KiB of probes per region behind the store cards, so a partial or torn streaming fill that misses
        // the probes keeps its stale macro blocks for good: the cards are harvested by the check that missed
        // it, and every later check is proven clean. With the flag, every bound such texture (extent up to
        // 64 MiB) is hashed in full at its once-a-frame check, cards or no cards, and a change the sampled
        // hash missed forces the upload below and logs through TW2_PortLog (RGPU_* never reaches the Android
        // log). Diagnostic only: identity without the flag file and the cvar both off, apart from the
        // full_hash baseline no longer being taken for extents the sampled path already covers in full.
        static const bool full_hash_flag = TW2_FlagFilePresent("tw2-full-hash.txt");
        const bool full_hash_on = REXCVAR_GET(tw2de_texture_full_hash) || full_hash_flag;
        if (full_hash_on) {
          KnowGuestExtent(fetch, t);
          const uint64_t extent = uint64_t(t.sample_sizes[0]) + t.sample_sizes[1];
          if (extent > (256u << 10) && extent <= (64u << 20)) {
            const uint64_t full = ContentHash(fetch, t);
            if (t.uploaded && hash == t.content_hash && t.full_hash && full != t.full_hash) {
              static uint32_t logged = 0;
              if (logged++ < 64) {
                char line[240];
                std::snprintf(line, sizeof(line),
                              "[stale617] frame %llu: texture %08X (%ux%u format %u, base %05X, extent %llu) "
                              "changed in guest memory, unseen by the sampled hash: uploaded again",
                              (unsigned long long)g_frame, texture_va, t.width, t.height, u32(fetch.Format()),
                              fetch.BasePage(), (unsigned long long)extent);
                TW2_PortLog(line);
              }
              hash ^= full;
            }
            t.full_hash = full;
          }
        }
        // tw2de (2026-11-05): a texture made from memexport windows on the GPU (the export branch above, content
        // hash 0 "so that the guest copy is uploaded once the results are there") already holds those results: their
        // hash is taken as its content's, no upload. Run a707b837: 41 textures (42.6 MB) made from windows in frames
        // 2914-2915 were then uploaded again from guest memory at 2916 in 79 ms, every one with the content its address
        // had held before. Only when every level with pending results was made from a window (PlanExportUntile's
        // 'complete', no fallback): a level read from guest memory before the results came could be stale.
        static const bool adopt_on = !REXCVAR_GET(tw2de_diag_no_export_adopt);
        // The empty path's forced hash (content_hash ^ 1) is not a real hash: never adopt it and never match
        // a parked texture with it; this bind must upload.
        const bool empty_forced = t.empty_upload && hash != t.content_hash;
        if (adopt_on && t.export_adopt && t.uploaded && t.content_hash == 0 && hash) {
          if (!empty_forced && ExtentAnyNonzero(t)) {
            t.export_adopt = false;
            t.content_hash = hash;
            ++g_texburst.adopted;
            g_texburst.adopted_bytes += HostTextureBytes(t);
          } else {
            // Adopting the hash of an empty extent would suppress the guest upload when the picture arrives.
            t.export_adopt = false;
            t.empty_upload = true;
          }
        }
        if (!t.uploaded || hash != t.content_hash) {
          // tw2de (2026-11-05): a parked texture of this address with this content goes back in place of an upload
          // (the slot then holds it; bound again from the top, where its check of this frame is already done).
          if (hash && !empty_forced && !full_hash_on &&
              TakeParkedLocked(texture_va, slot, desc, hash))
            return BindTextureLocked(texture_va, device_fetch, fx, ps_hash, fetch_slot);
          static uint32_t uploads_logged = 0;
          if (t.uploaded && full_hash_on && uploads_logged++ < 64)
            RGPU_INFO("[reupload] frame {}: texture {:08X} ({}x{} format {}, base {:05X})", g_frame, texture_va,
                      t.width, t.height, u32(fetch.Format()), fetch.BasePage());
          // tw2de (2026-11-05, [texburst]): a made texture's first upload, or a kept one's changed content; and
          // whether a host texture had this content already.
          const bool first = !t.uploaded;
          // tw2de (2026-12-27, rev 7): the content hash this texture was uploaded with before this upload, so the
          // empty case below can say whether it went from content to nothing (the 623 run's atlases did) or was
          // empty from the start. Log-only.
          const uint64_t prev_content_hash = t.content_hash;
          t.content_hash = hash;
          t.uploaded = Upload(t, fetch, false);
          t.verified_frame = g_frame;  // build 653: fresh-rehash priority window starts
          // tw2de (2026-12-22, the black menu): was there anything at all behind this copy? Recomputed in
          // full after EVERY upload: the old first-upload sampled scan let one stale nonzero byte disarm the
          // protection for the whole run, which is how an atlas filled later by a no-card writer stayed empty.
          {
            KnowGuestExtent(fetch, t);
            RecomputeEmptyUpload(t);
            if (t.empty_upload) {
              static std::atomic<unsigned> said{0};
              if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
                char line[220];
                std::snprintf(line, sizeof(line),
                              "texture empty at upload: %08X (%ux%u format %u) holds nothing in guest memory; hashed in "
                              "full every frame until it does",
                              texture_va, t.width, t.height, u32(fetch.Format()));
                TW2_PortLog(line);
              }
              // tw2de (2026-12-27, rev 7): a texture that held content and now reads empty is a different event from
              // one that was always empty, and the 623 run's glyph atlases (43505400 last) did exactly this in the
              // second before the guest stopped. This says which it is, with the extent's own word count, so "the
              // guest zeroed it" and "the port lost the write" stop looking alike. Log-only: no upload is skipped.
              if (!first && prev_content_hash != 0) {
                static std::atomic<unsigned> went{0};
                if (went.fetch_add(1, std::memory_order_relaxed) < 16) {
                  uint64_t nonzero_words = 0, total_words = 0;
                  ExtentNonzeroWords(t, nonzero_words, total_words);
                  char line[256];
                  std::snprintf(line, sizeof(line),
                                "[atlas-empty] %08X %ux%u format %u frame %llu held content %016llX and now reads "
                                "empty: %llu of %llu words nonzero, guest_va %08X export_adopt %d gpu_written %d",
                                texture_va, t.width, t.height, u32(fetch.Format()), (unsigned long long)g_frame,
                                (unsigned long long)prev_content_hash, (unsigned long long)nonzero_words,
                                (unsigned long long)total_words, t.guest_va, int(t.export_adopt),
                                int(t.gpu_written));
                  TW2_PortLog(line);
                }
              }
            }
          }
          t.composite_copied = ~0ull;  // the upload wrote over the parts
          if (tw2de::frame_timing::On() && hash) {
            ++(first ? g_texburst.uploads_new : g_texburst.uploads_changed);
            if (g_tex_contents.size() >= 65536)
              g_tex_contents.clear();
            auto [it, inserted] = g_tex_contents.try_emplace(ContentKey(desc, hash), texture_va);
            if (!inserted) {
              ++(it->second == texture_va ? g_texburst.dup_same : g_texburst.dup_other);
              g_texburst.dup_bytes += HostTextureBytes(t);
              g_texburst.dup_ms += g_last_upload_ms;
              it->second = texture_va;
            }
          }
          if (WatchedRangeLocked(fetch.BasePage() << 12, 4096)) {  // tw2de (2026-10-27, tw2de_diag_watch)
            u32 w = 0, h = 0, d = 0;
            fetch.Size(w, h, d);
            RGPU_INFO("[watch] frame {}: texture {:08X} ({}x{} format {}) uploaded from guest memory, hash {:016X}",
                      g_frame, texture_va, w, h, u32(fetch.Format()), hash);
          }
        }
      }
    }
    if (composite_count) {
      const bool timed = tw2de::frame_timing::On();  // tw2de (2026-11-06, [texburst])
      const auto composite_start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
      const uint32_t composite_copied_parts = CopyCompositeLocked(t, composite, composite_count);
      if (composite_suppressed_upload && composite_copied_parts < composite_count) {
        // Batch 2a D2: the upload was suppressed for a copy that did not fully land. Undo the
        // suppression so the next bind uploads from guest memory (composite_incomplete, set by the
        // copy, keeps the covers-all arm from suppressing it again until a copy completes).
        t.uploaded = false;
        t.checked_frame = ~0ull;
        static std::atomic<unsigned> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
          char line[240];
          std::snprintf(line, sizeof(line),
                        "composite incomplete: texture %08X copied %u of %u parts, guest upload re-armed",
                        texture_va, composite_copied_parts, composite_count);
          TW2_PortLog(line);
        }
      }
      if (timed) {
        ++g_texburst.composites;
        g_texburst.composite_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - composite_start).count();
      }
      if (fx)
        fx->depth_source = true;  // tw2de: bound again after a resolve (g_depth_epoch)
    }
    // tw2de (2026-10-19, the colour flash): a texture neither a resolve nor an upload filled is sampled with what
    // its new image's memory held (deko3d does not clear it).
    if (!t.gpu_written && !t.uploaded) {
      static uint32_t logged = 0;
      if (logged++ < 32) {
        RGPU_WARN("[flash] frame {}: texture {:08X} ({}x{} format {}{}) sampled with nothing written to it (the "
                  "upload from guest memory failed)",
                  g_frame, texture_va, t.width, t.height, u32(fetch.Format()), fetch.Tiled() ? ", tiled" : "");
        // tw2de (2026-12-20): the same fact through the port logger. RGPU_* never reaches the exported log on Android
        // (a 24 MB run carries no [renut] or [gpu] line at all), so this one - the line that says a sampled texture
        // has nothing in it, which is what a black screen looks like from here - has been invisible every time.
        char line[240];
        std::snprintf(line, sizeof(line),
                      "texture with nothing in it: %08X %ux%u format %u%s (the upload from guest memory failed)",
                      texture_va, t.width, t.height, u32(fetch.Format()), fetch.Tiled() ? ", tiled" : "");
        TW2_PortLog(line);
      }
    }
  }
  // tw2de (2026-12-22, black menu): post-refresh periodic facts for small textures, throttled per VA by
  // frame and by bind count (so it still prints if g_frame is not advancing). This is the line that says
  // whether the guest extent holds a picture after the refresh has had its chance.
  static const bool texture_periodic_bind_on = TW2_FlagFilePresent("tw2-texture-periodic.txt");
  if (texture_periodic_bind_on && t.width <= 512 && t.height <= 512 && t.resolves == 0) {
    struct PeriodicSeen {
      uint64_t frame = 0;
      uint32_t binds = 0;
    };
    static std::unordered_map<uint32_t, PeriodicSeen> periodic_seen;
    auto it = periodic_seen.find(texture_va);
    if (it == periodic_seen.end() && periodic_seen.size() < 256)
      it = periodic_seen.emplace(texture_va, PeriodicSeen{}).first;
    if (it != periodic_seen.end()) {
      PeriodicSeen &seen = it->second;
      ++seen.binds;
      if (seen.frame == 0 || g_frame - seen.frame >= 60 || seen.binds >= 600) {
        seen.frame = g_frame;
        seen.binds = 0;
        uint64_t nonzero = 0, total = 0;
        ExtentNonzeroWords(t, nonzero, total);
        char line[640];
        std::snprintf(line, sizeof(line),
                      "texture periodic bind: frame %llu va %08X data %08X extent %u nonzero_words %llu/%llu "
                      "uploaded %d gpu_written %d empty_upload %d content %016llX last %016llX checked %llu "
                      "lock %d dynamic %d sample_known %d %ux%u guest_format %u host_format %u tiled %d pitch %u "
                      "exp %d mips %u composite %u depth_source %d",
                      (unsigned long long)g_frame, texture_va, tw2_bind_data,
                      t.sample_sizes[0] + t.sample_sizes[1], (unsigned long long)nonzero,
                      (unsigned long long)total, int(t.uploaded), int(t.gpu_written), int(t.empty_upload),
                      (unsigned long long)t.content_hash, (unsigned long long)t.last_hash,
                      (unsigned long long)t.checked_frame, int(t.lock_driven), int(t.dynamic),
                      int(t.sample_known), t.width, t.height, u32(fetch.Format()), u32(t.host_format),
                      int(fetch.Tiled()), fetch.PitchTexels(), fetch.ExpAdjust(), t.mip_levels, composite_count,
                      int(depth_source != nullptr));
        TW2_PortLog(line);
      }
    }
  }
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
  // tw2de (2026-12-21): a texture over the movie's surface is the movie whichever path made it, so its next bind hashes
  // and uploads it from the decoded picture's clock instead of trusting the store cards (the `always_hash` above).
  if (tw2_is_movie) {
    t.movie = true;
    // tw2de (2026-12-21): the guest's own frame is drawing the decoded movie (see NoteGuestMovieDraw).
    if (TW2_UsmPictureSeq != nullptr && TW2_UsmPictureSeq() != 0)
      tw2de::renut_gpu::NoteGuestMovieDraw();
  }
  if (t.words)
    tw2de::renut_gpu::CountDepthFloatSampled();  // tw2de (2026-10-18): a depth resolve's float target sampled
  if (fx) {
    fx->transition[0] = &t;
    fx->float_sampled = t.words != nullptr;
  }
  binding.dimension = t.dimension;
  binding.empty_upload = t.empty_upload;
  binding.gpu_written = t.gpu_written;
  binding.census_gen = t.content_hash ^ (t.resolves * 0x9E3779B97F4A7C15ull);
  {
    const bool tw2_no_alpha_mask_rgb = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();  // AAAA escape default OFF (571 picture), opt-in
    // Build 653 AO-black root candidate: the AO taps/final normal inputs
    // (69018B8C fetch2 normal320, 9AA5D944 fetch2 normal-down; ao320 grey
    // is a no-op) are fmt6/60A resolve destinations with swap_rb set, so
    // SwizzleMapping cancels the guest swizzle to identity RGBA. If the
    // resolve copy did not store X/Z exchanged for these in-place
    // destinations, the taps read normal.z as x and x as z: the occlusion
    // hemisphere points into the surface and AO saturates black while
    // lighting (same dest class, colour-correct since 628) stays sane.
    // Sample them with the guest swizzle applied literally (0x688 through
    // the swap_rb view = stored B,G,R,A), scoped to the two AO PS only.
    // Escape: tw2-no-ao-normal-unswap.txt (restart to toggle).
    static const bool ao_normal_unswap =
        !TW2_FlagFilePresent("tw2-no-ao-normal-unswap.txt");
    const uint32_t ao_ps = uint32_t(ps_hash >> 32);
    const bool ao_unswap = ao_normal_unswap && swizzle == 0x60Au &&
                           t.render_target && t.view_swap_red_blue &&
                           u32(fetch.Format()) == 6u &&
                           (ao_ps == 0x69018B8Cu || ao_ps == 0x9AA5D944u);
    if (ao_unswap) {
      static std::atomic<unsigned> said{0};
      const unsigned n = said.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= 8 || n % 600 == 0) {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "[ao-normal-unswap] ps %08X va %08X %ux%u swizzle 60A -> eff 688 "
                      "(guest B,G,R,A literal) #%u",
                      ao_ps, texture_va, t.width, t.height, n);
        TW2_PortLog(line);
      }
    }
    const u32 effective_swizzle =
        tw2_alpha_mask && !tw2_no_alpha_mask_rgb ? 0x6DBu
        : ao_unswap                              ? 0x688u
                                                 : swizzle;
    binding.eff_swizzle = effective_swizzle;
    binding.slot = SlotForSwizzle(t, effective_swizzle);
    // tw2de (build 616 swizzle census): a 1280x672 resolve destination
    // sampled through its own slot (incl. the slot_alias_keep widening),
    // same line shape (path 1); the ResolvedAlias branch above is path 0.
    if (t.render_target && t.width == 1280 && t.height == 672)
      LogSwizzleAliasBind(texture_va, t.guest_va, u32(fetch.Format()), u32(t.guest_format), swizzle,
                          effective_swizzle, t.view_swizzle, t.view_swap_red_blue, ps_hash, 1);
  }
  if (t.la_dead || t.la_watch)
    LookAheadUsedLocked(t);  // TW2 (2026-11-14, tw2de_lookahead)
  // tw2de (2026-10-19, tw2de_deko3d_depth_handover): its content where it is.
  if (t.handed_from || t.held_current) {
    const bool tw2_no_alpha_mask_rgb_h = tw2_alpha_mask &&
          !Tw2AlphaMaskRgbOn();  // AAAA escape default OFF (571 picture), opt-in
    const u32 handed_swizzle = tw2_alpha_mask && !tw2_no_alpha_mask_rgb_h ? 0x6DBu : swizzle;
    const uint32_t handed = DepthHandOverSlotLocked(
        t, SwizzleMapping(handed_swizzle, t.view_swap_red_blue, t.host_format), fx);
    if (handed != UINT32_MAX)
      binding.slot = handed;
  }
  // Build 636 (gen-mips): sample the generated chain instead of the
  // single guest level when one is ready (or generate it now, within
  // budget). Excluded here: anything whose slot was overridden above
  // (hand-over), resolve/movie/depth-words content, alpha-mask atlases.
  if (!t.render_target && !t.gpu_written && !t.words && !t.movie_upload && !tw2_is_movie &&
      !t.handed_from && !t.held_current) {
    uint32_t gen_levels = 0;
    // work1013d checker census class (log-only, below): 1 sidecar,
    // 2 guest-chain LOD-opened, 3 single-level kept, 4 capped chain,
    // 5 chain kept by escape. Set in each branch, read once after.
    uint32_t checker1013_class = 0;
    const uint32_t gen_slot =
        GenMipsSlotLocked(t, device_fetch, binding.eff_swizzle, fx, tw2_alpha_mask, gen_levels);
    if (gen_slot != UINT32_MAX && gen_levels > 1) {
      checker1013_class = 1;
      binding.slot = gen_slot;
      binding.gen_levels = gen_levels;
    } else if (t.mip_levels > 1 && device_fetch.MinMipLevel() == 0 &&
               device_fetch.MaxMipLevel() == 0 &&
               device_fetch.MipFilter() != TextureFilter::Point &&
               // Build 648 (checker lane): BaseMap binds were excluded
               // from the 647 open, and the census shows the terrain
               // splat shader's (5F549466) largest inputs are exactly
               // those: fetch0 fmt18 512x512 linear/clamp/BaseMap and
               // fetch1 fmt2 1024x1024 point/BaseMap (index map), 780
               // draws each, while the opened binds sampled in 647 were
               // small 128-256 linear detail textures -- opening those
               // changed nothing visible. Open BaseMap too when the
               // guest chain is resident (host mip_levels > 1) and the
               // bind is linearly filtered; point-filtered binds (the
               // splat index map, RT-style data) keep base level whole.
               // SamplerSlotUncached already turns gen_levels > 1 into
               // maxLOD = levels-1 with linear mipmap mode. Escape:
               // tw2-no-basemap-lod-open.txt (restart to toggle); the
               // 647 escape below still disables the whole open.
               !(device_fetch.MipFilter() == TextureFilter::BaseMap &&
                 (device_fetch.MinFilter() == TextureFilter::Point ||
                  device_fetch.MagFilter() == TextureFilter::Point))) {
      // Root fix (blur audit, post-644): the guest chain is uploaded
      // (header min 0, max 7-10 on world binds; host mip_levels > 1),
      // but the device fetch dword4 arrives 0..0 on every world bind
      // (623 census: fmt20/18/2 all mips 0..0), so SamplerSlotUncached
      // built LOD 0..0 and distance sampled level 0 only -- shimmer
      // plus minification mush, aniso floor tapping one level. The
      // native-state MinMipLevel cap defaults to 0 and SetTexture
      // narrows the header max to it. Open maxLOD to the host chain
      // through the same gen_levels channel the sidecar uses; binds
      // declaring a nonzero range keep the guest cap whole, and
      // single-level/menu/RT binds are identity. Escape:
      // tw2-no-mip-lod-open.txt (restart to toggle).
      checker1013_class = 2;
      static const bool no_mip_lod_open = TW2_FlagFilePresent("tw2-no-mip-lod-open.txt");
      static const bool no_basemap_lod_open =
          TW2_FlagFilePresent("tw2-no-basemap-lod-open.txt");
      const bool basemap = device_fetch.MipFilter() == TextureFilter::BaseMap;
      // Build 648 coverage counters: 647's 8-line log cap could not
      // prove which binds the open reached. Count every bind through
      // this block by class and summarise every 100k, so one log
      // decides coverage (opened vs BaseMap-kept vs single-level).
      // work1040b: plain counters (render-thread only, like the
      // single_seen/early_seen/checker1008_seen maps beside the
      // gen-mips censuses below; atomics bought nothing).
      static unsigned long long cov_total = 0, cov_linear = 0, cov_basemap = 0,
          cov_kept = 0;
      const unsigned long long cov_n = ++cov_total;
      if (!no_mip_lod_open && !(basemap && no_basemap_lod_open)) {
        binding.gen_levels = t.mip_levels;
        ++(basemap ? cov_basemap : cov_linear);
        static unsigned mip_lod_said = 0;
        if (mip_lod_said++ < 8 || (basemap && cov_basemap <= 8)) {
          char line[256];
          std::snprintf(line, sizeof(line),
                        "[%s] %08X guest fmt %u %ux%ux%u stacked %d host levels %u device "
                        "mips 0..0 filt %u/%u/%u -> sampler maxLOD %u (escapes "
                        "tw2-no-mip-lod-open.txt tw2-no-basemap-lod-open.txt)",
                        basemap ? "basemap-lod-open" : "mip-lod-open", texture_va,
                        u32(t.guest_format), t.width, t.height, t.depth, int(t.stacked),
                        t.mip_levels, u32(device_fetch.MagFilter()),
                        u32(device_fetch.MinFilter()), u32(device_fetch.MipFilter()),
                        t.mip_levels - 1);
          TW2_PortLog(line);
        }
      } else {
        checker1013_class = 5;
        ++cov_kept;
      }
      if (cov_n % 100000 == 0) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[checker-mip] chain binds %llu linear-opened %llu basemap-opened %llu "
                      "kept-by-escape %llu",
                      cov_n, cov_linear, cov_basemap, cov_kept);
        TW2_PortLog(line);
      }
    } else if (t.mip_levels <= 1) {
      checker1013_class = 3;
      // Single-level binds neither gen-mips nor the LOD open helped:
      // the remaining checker/far population, named per distinct VA
      // (build 653: the first-8 cap named one 64x64 texture eight
      // times and never the ground; dedupe by VA+ps, up to 256
      // distinct, then a denominator summary every 100k binds).
      static unsigned long long single_total = 0;
      const unsigned long long n = ++single_total;
      static std::unordered_map<uint64_t, uint32_t> single_seen;
      const uint64_t single_key = (uint64_t(texture_va) << 32) ^ (ps_hash & 0xFFFFFFFFull);
      const bool single_new = single_seen.size() < 256 &&
                              single_seen.emplace(single_key, 1).second;
      if (single_new || n % 100000 == 0) {
        char line[384];
        std::snprintf(line, sizeof(line),
                      "[checker-mip] single-level bind %08X ps %016llX guest fmt %u host %u "
                      "%ux%ux%u stacked %d addr %u/%u filt %u/%u/%u changes %u dynamic %d "
                      "uploaded %d empty %d lock %d hash0 %d device mips %u..%u "
                      "(#%llu distinct %zu; gen-mips gate rejected/deferred)",
                      texture_va, (unsigned long long)ps_hash, u32(t.guest_format),
                      u32(t.host_format), t.width, t.height, t.depth, int(t.stacked),
                      u32(device_fetch.Address(0)), u32(device_fetch.Address(1)),
                      u32(device_fetch.MagFilter()), u32(device_fetch.MinFilter()),
                      u32(device_fetch.MipFilter()), unsigned(t.changes), int(t.dynamic),
                      int(t.uploaded), int(t.empty_upload), int(t.lock_driven),
                      int(t.content_hash == 0), device_fetch.MinMipLevel(),
                      device_fetch.MaxMipLevel(), n, single_seen.size());
        TW2_PortLog(line);
      }
    } else if (t.mip_levels > 1) {
      checker1013_class = 4;
      // work753 checker census (log-only, no behaviour change, no
      // flag -- bounded like [checker-mip] above): chained binds
      // that reached neither the gen-mips sidecar nor the LOD open,
      // so SamplerSlotUncached keeps the guest maxLOD cap whole
      // (BaseMap: maxLOD = MinMipLevel; else MaxMipLevel, before
      // its size clamp). Until now this class was uncounted: not in
      // chain binds (0..0 only), not in single-level. A guest cap
      // well under the resident chain on a large linear diffuse is
      // exactly distance checker, so count the denominator, the
      // exclusion reasons (overlapping), and the dock-shaped tiers,
      // and name distinct relevant binds (VA/ps/fmt/size/range) up
      // to 256. Relevant = capped below the chain, >=128, linear
      // min/mag; strong = relevant, >=256, eff-max <=2, gap >=3.
      // Bias/aniso are the device fetch's (work750 lane A S4), over
      // relevant binds only. Scope is this block's population
      // (non-RT/movie/words/hand-over); sidecar and LOD-opened
      // binds above are opened, not capped, and stay out. The n==1
      // summary proves engagement: no [checker753] line beside a
      // [checker-mip] chain summary means this class was empty.
      // work1039b: plain counters (see rt1021 note); plain cap_seen/
      // cap_last_key beside them already assume render-thread only.
      static unsigned long long cap_total = 0, cap_nonzero = 0,
          cap_point_mip = 0, cap_basemap_point = 0, cap_capped = 0,
          cap_relevant = 0, cap_strong = 0, cap_neg_bias = 0,
          cap_bias_le_m1 = 0, cap_aniso_le1 = 0;
      const unsigned long long n = ++cap_total;
      const uint32_t dev_min = device_fetch.MinMipLevel();
      const uint32_t dev_max = device_fetch.MaxMipLevel();
      const bool basemap = device_fetch.MipFilter() == TextureFilter::BaseMap;
      const uint32_t eff_max = basemap ? dev_min : dev_max;
      const uint32_t chain_max = t.mip_levels - 1;
      const bool capped = eff_max < chain_max;
      const bool linear = device_fetch.MinFilter() != TextureFilter::Point &&
                          device_fetch.MagFilter() != TextureFilter::Point;
      const uint32_t largest = std::max(t.width, t.height);
      const bool relevant = capped && linear && largest >= 128;
      const bool strong = relevant && largest >= 256 && eff_max <= 2 &&
                          chain_max - eff_max >= 3;
      if (dev_min != 0 || dev_max != 0)
        ++cap_nonzero;
      if (device_fetch.MipFilter() == TextureFilter::Point)
        ++cap_point_mip;
      if (basemap && !linear)
        ++cap_basemap_point;
      if (capped)
        ++cap_capped;
      if (strong)
        ++cap_strong;
      bool cap_new = false;
      static std::unordered_map<uint64_t, uint32_t> cap_seen;
      if (relevant) {
        ++cap_relevant;
        if (device_fetch.LodBias() < 0)
          ++cap_neg_bias;
        if (device_fetch.LodBias() <= -32)
          ++cap_bias_le_m1;
        if (device_fetch.Anisotropy() <= 1)
          ++cap_aniso_le1;
        const uint64_t cap_key =
            (uint64_t(texture_va) << 32) ^ (ps_hash & 0xFFFFFFFFull) ^
            (uint64_t(u32(t.guest_format)) * 0x9E3779B97F4A7C15ull) ^
            (uint64_t(t.width) << 20) ^ uint64_t(t.height) ^
            (uint64_t(dev_min) << 40) ^ (uint64_t(dev_max) << 44) ^
            (uint64_t(u32(device_fetch.MipFilter())) << 48);
        static uint64_t cap_last_key = 0;
        if (cap_key != cap_last_key) {
          cap_last_key = cap_key;
          cap_new = cap_seen.size() < 256 && cap_seen.emplace(cap_key, 1).second;
        }
      }
      if (cap_new) {
        char line[384];
        std::snprintf(line, sizeof(line),
                      "[checker753] capped-chain bind %08X ps %016llX guest fmt %u host %u "
                      "%ux%ux%u levels %u addr %u/%u filt %u/%u/%u device mips %u..%u "
                      "eff-max %u gap %u strong %d alpha-mask %d bias %d aniso %u "
                      "(#%llu distinct-relevant %zu; guest cap kept, log-only)",
                      texture_va, (unsigned long long)ps_hash, u32(t.guest_format),
                      u32(t.host_format), t.width, t.height, t.depth, t.mip_levels,
                      u32(device_fetch.Address(0)), u32(device_fetch.Address(1)),
                      u32(device_fetch.MagFilter()), u32(device_fetch.MinFilter()),
                      u32(device_fetch.MipFilter()), dev_min, dev_max, eff_max,
                      chain_max - eff_max, int(strong), int(tw2_alpha_mask),
                      int(device_fetch.LodBias()), unsigned(device_fetch.Anisotropy()), n,
                      cap_seen.size());
        TW2_PortLog(line);
      }
      if (n == 1 || n == 100 || n == 1000 || n == 10000 || n % 100000 == 0) {
        char line[384];
        std::snprintf(line, sizeof(line),
                      "[checker753] silent-chain binds %llu nonzero-range %llu point-mip %llu "
                      "basemap-point %llu capped-below-chain %llu relevant-binds %llu "
                      "strong-binds %llu distinct-relevant %zu relevant-neg-bias %llu "
                      "relevant-bias-le-1 %llu relevant-aniso-le1 %llu (log-only census)",
                      n, cap_nonzero,
                      cap_point_mip,
                      cap_basemap_point,
                      cap_capped,
                      cap_relevant,
                      cap_strong, cap_seen.size(),
                      cap_neg_bias,
                      cap_bias_le_m1,
                      cap_aniso_le1);
        TW2_PortLog(line);
      }
    }
    // work1013d checker/haze census (log-only, no behaviour change,
    // no flag): the 698 log proves BC3-chain sidecar engagement (52
    // textures) and 100k chain binds, but [checker-mip] has no
    // format/bias composition, so the bind-weighted population that
    // still samples a guest packed tail (chained BC1/BC2/BC5/R8G8/
    // RGBA8, BaseMap/alpha-mask BC3, sidecar-deferred BC3) is
    // invisible, and guest LodBias on sidecar/LOD-opened binds is
    // counted nowhere (checker753 counts capped binds only, a class
    // empty in 698). Negative bias shifts Vulkan LOD sharper before
    // the min/maxLOD clamp, so a -1 bias population aliases one
    // level earlier than the cap table alone predicts. Count binds
    // by outcome class, host format (sidecar + guest-chain), bias
    // bucket (chain classes), alpha-mask share and guest levels;
    // name distinct non-BC3 guest-chain textures (<=64 lines).
    // Summary at bind 1 and every 100k census binds.
    {
      using F1013 = plume::RenderFormat;
      auto fmt1013 = [](F1013 f) -> uint32_t {
        switch (f) {
        case F1013::BC1_UNORM: return 0;
        case F1013::BC2_UNORM: return 1;
        case F1013::BC3_UNORM: return 2;
        case F1013::BC4_UNORM: return 3;
        case F1013::BC5_UNORM: return 4;
        case F1013::R8_UNORM: return 5;
        case F1013::R8G8_UNORM: return 6;
        case F1013::R8G8B8A8_UNORM: return 7;
        default: return 8;
        }
      };
      // work1039b: plain counters (see rt1021 note); plain
      // chain1013_seen beside them already assumes render-thread only.
      static unsigned long long c1013_total = 0;
      static unsigned long long c1013_class[6]{};
      static unsigned long long c1013_side_fmt[9]{};
      static unsigned long long c1013_chain_fmt[9]{};
      static unsigned long long c1013_bias[4]{};
      static unsigned long long c1013_alpha = 0, c1013_alpha_chain = 0;
      static unsigned long long c1013_chain_levels[3]{};
      static unsigned long long c1013_chain_big = 0;
      // work1019c: single-level (class 3) composition. Sidecar and
      // guest-chain binds got a format split in work1013d; the
      // single-level class -- the population a next admission slice
      // would move (signed BC5/BC4, packed, small/strip, clamp,
      // alpha-mask, point/BaseMap) -- got only a total and <=256
      // named VAs, so its bind weight by format/size/filter was
      // unpriceable and any widening would be blind. Count it the
      // same way; log-only, no admission change.
      static unsigned long long c1013_single_fmt[9]{};
      static unsigned long long c1013_single_size[3]{};
      static unsigned long long c1013_single_point = 0,
          c1013_single_basemap = 0, c1013_single_wrap = 0,
          c1013_single_alpha = 0;
      const unsigned long long n1013 =
          ++c1013_total;
      if (checker1013_class < 6)
        ++c1013_class[checker1013_class];
      if (checker1013_class == 1)
        ++c1013_side_fmt[fmt1013(t.host_format)];
      if (checker1013_class == 2) {
        ++c1013_chain_fmt[fmt1013(t.host_format)];
        ++c1013_chain_levels[t.mip_levels <= 5 ? 0 : t.mip_levels <= 8 ? 1 : 2];
        if (std::max(t.width, t.height) >= 256)
          ++c1013_chain_big;
        if (t.host_format != F1013::BC3_UNORM) {
          static std::unordered_map<uint64_t, uint32_t> chain1013_seen;
          const uint64_t key1013 =
              (uint64_t(texture_va) << 32) ^ (ps_hash & 0xFFFFFFFFull);
          if (chain1013_seen.size() < 64 &&
              chain1013_seen.emplace(key1013, 1).second) {
            char line[288];
            std::snprintf(line, sizeof(line),
                          "[checker1013] guest-chain non-BC3 %08X ps %016llX guest fmt %u "
                          "host %u %ux%u levels %u filt %u/%u/%u bias %d aniso %u "
                          "alpha-mask %d (guest packed tail sampled, log-only)",
                          texture_va, (unsigned long long)ps_hash,
                          u32(t.guest_format), u32(t.host_format), t.width, t.height,
                          t.mip_levels, u32(device_fetch.MagFilter()),
                          u32(device_fetch.MinFilter()), u32(device_fetch.MipFilter()),
                          int(device_fetch.LodBias()),
                          unsigned(device_fetch.Anisotropy()), int(tw2_alpha_mask));
            TW2_PortLog(line);
          }
        }
      }
      if (checker1013_class == 3) {
        ++c1013_single_fmt[fmt1013(t.host_format)];
        const uint32_t largest1013 = std::max(t.width, t.height);
        ++c1013_single_size[largest1013 < 128 ? 0 : largest1013 < 256 ? 1 : 2];
        if (device_fetch.MinFilter() == TextureFilter::Point ||
            device_fetch.MagFilter() == TextureFilter::Point ||
            device_fetch.MipFilter() == TextureFilter::Point)
          ++c1013_single_point;
        if (device_fetch.MipFilter() == TextureFilter::BaseMap)
          ++c1013_single_basemap;
        if ((device_fetch.Address(0) == TextureAddress::Wrap ||
             device_fetch.Address(0) == TextureAddress::Mirror) &&
            (device_fetch.Address(1) == TextureAddress::Wrap ||
             device_fetch.Address(1) == TextureAddress::Mirror))
          ++c1013_single_wrap;
        if (tw2_alpha_mask)
          ++c1013_single_alpha;
      }
      if (checker1013_class == 1 || checker1013_class == 2) {
        const int bias1013 = int(device_fetch.LodBias());
        ++c1013_bias[bias1013 <= -32 ? 0 : bias1013 < 0 ? 1 : bias1013 == 0 ? 2 : 3];
      }
      if (tw2_alpha_mask) {
        ++c1013_alpha;
        if (checker1013_class == 2 || checker1013_class == 3)
          ++c1013_alpha_chain;
      }
      // work1019c: log-spaced (1/1k/10k/100k...), as work1018d did
      // for bc3-deep -- bind 1 alone (pre-scene) plus 100k left a
      // short gameplay run with no composition line at all.
      if (n1013 == 1 || n1013 == 1000 || n1013 == 10000 ||
          n1013 % 100000 == 0) {
        auto load1013 = [](unsigned long long a) { return a; };
        char line[448];
        std::snprintf(line, sizeof(line),
                      "[checker1013] binds %llu sidecar %llu guest-chain %llu single %llu "
                      "capped %llu escape-kept %llu alpha-mask %llu alpha-chain-or-single %llu "
                      "bias le-1 %llu neg %llu zero %llu pos %llu (log-only census)",
                      n1013, load1013(c1013_class[1]), load1013(c1013_class[2]),
                      load1013(c1013_class[3]), load1013(c1013_class[4]),
                      load1013(c1013_class[5]), load1013(c1013_alpha),
                      load1013(c1013_alpha_chain), load1013(c1013_bias[0]),
                      load1013(c1013_bias[1]), load1013(c1013_bias[2]),
                      load1013(c1013_bias[3]));
        TW2_PortLog(line);
        std::snprintf(line, sizeof(line),
                      "[checker1013] chain-fmt bc1 %llu bc2 %llu bc3 %llu bc4 %llu bc5 %llu "
                      "r8 %llu r8g8 %llu rgba %llu other %llu levels2-5 %llu 6-8 %llu 9+ %llu "
                      "big256 %llu side-fmt bc1 %llu bc2 %llu bc3 %llu bc5 %llu other %llu",
                      load1013(c1013_chain_fmt[0]), load1013(c1013_chain_fmt[1]),
                      load1013(c1013_chain_fmt[2]), load1013(c1013_chain_fmt[3]),
                      load1013(c1013_chain_fmt[4]), load1013(c1013_chain_fmt[5]),
                      load1013(c1013_chain_fmt[6]), load1013(c1013_chain_fmt[7]),
                      load1013(c1013_chain_fmt[8]), load1013(c1013_chain_levels[0]),
                      load1013(c1013_chain_levels[1]), load1013(c1013_chain_levels[2]),
                      load1013(c1013_chain_big), load1013(c1013_side_fmt[0]),
                      load1013(c1013_side_fmt[1]), load1013(c1013_side_fmt[2]),
                      load1013(c1013_side_fmt[4]),
                      load1013(c1013_side_fmt[3]) + load1013(c1013_side_fmt[5]) +
                          load1013(c1013_side_fmt[6]) + load1013(c1013_side_fmt[7]) +
                          load1013(c1013_side_fmt[8]));
        TW2_PortLog(line);
        std::snprintf(line, sizeof(line),
                      "[checker1013] single-fmt bc1 %llu bc2 %llu bc3 %llu bc4 %llu bc5 %llu "
                      "r8 %llu r8g8 %llu rgba %llu other %llu size lt128 %llu 128-255 %llu "
                      "ge256 %llu point %llu basemap %llu wrap %llu alpha %llu",
                      load1013(c1013_single_fmt[0]), load1013(c1013_single_fmt[1]),
                      load1013(c1013_single_fmt[2]), load1013(c1013_single_fmt[3]),
                      load1013(c1013_single_fmt[4]), load1013(c1013_single_fmt[5]),
                      load1013(c1013_single_fmt[6]), load1013(c1013_single_fmt[7]),
                      load1013(c1013_single_fmt[8]), load1013(c1013_single_size[0]),
                      load1013(c1013_single_size[1]), load1013(c1013_single_size[2]),
                      load1013(c1013_single_point), load1013(c1013_single_basemap),
                      load1013(c1013_single_wrap), load1013(c1013_single_alpha));
        TW2_PortLog(line);
      }
    }
  }
  binding.stacked = t.stacked;
  binding.scale = t.scale;
  binding.lod_scale = t.extra_levels ? t.scale : RenderScale{};
  binding.drs_code = t.drs_code;  // tw2de (2026-11-07, dynamic resolution)
  if (tw2_is_movie)
    NoteMovieBindingSource(t, false);  // tw2de (2026-12-24): owner sampled
  LogPointRtBind(texture_va, device_fetch, t, ps_hash, fetch_slot, "main");
  return binding;
}

// tw2de (2026-12-20): the movie texture's bytes, hashed, on a clock. Printed every five seconds by the present tally so
// the run shows a series instead of one reading near its start: a hash that never moves over minutes means the decoder
// writes nothing into the texture the game samples, and a hash that moves means it does and the fault is further on.
void MovieTextureSampleText(char* out, size_t n) {
  if (n == 0)
    return;
  const uint32_t data = g_movie_data.load(std::memory_order_relaxed);
  const uint32_t pitch = g_movie_pitch.load(std::memory_order_relaxed);
  const uint32_t height = g_movie_height.load(std::memory_order_relaxed);
  const uint32_t va = g_movie_va.load(std::memory_order_relaxed);
  if (data < 0x1000u || pitch == 0) {
    std::snprintf(out, n, "no movie texture named yet");
    return;
  }
  const auto *p = GuestPhysicalPtr<const uint8_t>(data);  // data is a GPU physical address
  // The whole surface, at a stride that keeps the reads near 4096 whatever its size (a 1280x720 frame is 3.7 MB, so one
  // read in 900 bytes).
  uint64_t bytes = uint64_t(pitch) * 4ull * (height ? height : 720u);
  if (bytes < 4096ull)
    bytes = 4096ull;
  if (bytes > 16ull * 1024ull * 1024ull)
    bytes = 16ull * 1024ull * 1024ull;
  const uint32_t stride = uint32_t(bytes / 4096ull) ? uint32_t(bytes / 4096ull) : 1u;
  uint64_t hash = 1469598103934665603ull;
  uint32_t reads = 0, nonzero = 0, first = p[0], first_nonzero = 0;
  for (uint64_t i = 0; i < bytes; i += stride) {
    const uint8_t b = p[i];
    hash = (hash ^ b) * 1099511628211ull;
    ++reads;
    if (b != 0) {
      ++nonzero;
      if (first_nonzero == 0)
        first_nonzero = b;
    }
  }
  std::snprintf(out, n, "va %08X data %08X pitch %u height %u: hash %016llX, %u of %u samples non-zero, first %02X %02X",
                va, data, pitch, height, static_cast<unsigned long long>(hash), nonzero, reads, first,
                first_nonzero);
}

void TextureGuestExtent(const TextureFetch &fetch, uint32_t pages[2], uint32_t sizes[2]) {
  // Memo over the fetch constant: while memexport results are pending, every
  // draw asks for its textures' extents (DrawNeedsExportFlush), and the layout
  // math cost more than the rest of the check.
  struct Entry {
    uint32_t key[6];
    uint32_t pages[2];
    uint32_t sizes[2];
    bool valid;
  };
  static_assert(sizeof(fetch.dword) == sizeof(Entry::key));
  // tw2de (2026-10-19, render-thread proposal 4): a plain static table of 256 (12 KB): both callers run on the render
  // thread (the draw's export check, KnowGuestExtent), and the thread-local one (48 KB, more than the A57's L1) cost a
  // call to read the thread pointer at every access (-mtp=soft).
  static Entry memo[256] = {};
  uint32_t key[6];
  std::memcpy(key, fetch.dword, sizeof(key));
  uint32_t hash = 0;
  for (uint32_t word : key)
    hash = (hash ^ word) * 0x9E3779B1u;
  Entry &entry = memo[hash >> 24];
  if (entry.valid && std::memcmp(entry.key, key, sizeof(key)) == 0) {
    std::memcpy(pages, entry.pages, sizeof(entry.pages));
    std::memcpy(sizes, entry.sizes, sizeof(entry.sizes));
    return;
  }

  uint32_t base_bytes, mip_bytes;
  GetTextureDataSizes(fetch, base_bytes, mip_bytes);
  pages[0] = fetch.BasePage();
  sizes[0] = base_bytes;
  pages[1] = mip_bytes ? fetch.MipPage() : 0;
  sizes[1] = mip_bytes;
  std::memcpy(entry.key, key, sizeof(key));
  std::memcpy(entry.pages, pages, sizeof(entry.pages));
  std::memcpy(entry.sizes, sizes, sizeof(entry.sizes));
  entry.valid = true;
}

void MarkResolveWrittenLocked(HostTexture *texture) {
  if (!texture)
    return;
  texture->gpu_written = true;
  texture->written_frame = g_frame;
  texture->uploaded = true;
  // tw2de (2026-12-23, black menu): a resolve into the movie surface overwrites the uploaded
  // picture in the host texture, but the re-upload was gated on the picture seq changing. When
  // the seq froze (held menu loop picture), the first resolve after it left black RT content
  // sampled forever. Re-arm: the next movie bind re-uploads the held picture over the resolve.
  // tw2de (2026-12-24, movie gate): identify the movie by the data this
  // destination reads (or the named VA), not only by the flag a previous
  // bind happened to set: the resolve destination object may never have
  // been bound as the movie (resolve-before-bind, or the naming bind ran
  // before naming), and distinct objects over the same surface each carry
  // their own movie_seq, so the seq must be re-armed on THIS object.
  // Bumping g_texture_epoch is load-bearing: FillTextures memoises a
  // bind for the frame keyed by VA+fetch, so a same-VA/fetch bind after
  // this resolve would hit the memo and never re-run the gate at all
  // (F20 single-shot: seq 1 uploaded, held/seq2/pattern/recovery binds
  // sampled the resolve black; only a different-VA exp-2 bind uploaded).
  {
    bool is_movie = texture->movie;
    if (!is_movie) {
      const uint32_t movie_va = tw2de::renut_gpu::EmptyMovieTexture();
      const uint32_t movie_data = g_movie_data.load(std::memory_order_relaxed);
      if (movie_va != 0 && texture->guest_va == movie_va) {
        is_movie = true;
      } else if (movie_data != 0) {
        TextureFetch fetch;
        std::memcpy(fetch.dword, texture->desc, sizeof(fetch.dword));
        if (fetch.IsTexture()) {
          const TextureLevelLayout level = GetTextureLevelLayout(fetch, 0);
          is_movie = ((level.page << 12) + level.offset) == movie_data;
        }
      }
    }
    if (is_movie) {
      texture->movie = true;
      texture->movie_seq = 0;
      texture->movie_seq_retries = 0;
      ++g_texture_epoch;
    }
  }
  texture->used_frame = g_frame;
  // Batch 6 G10: harvest the destination's guest extent cards and arm the
  // proven interval, every resolve - a guest write between resolves is
  // cleared by the later one, so only a write after the last resolve can
  // invalidate the alias (BindTextureLocked). Cost is the page-card loop
  // over the extent per resolve (~900 pages for the menu composite).
  if (tw2de::renut_gpu::StoreCardsOn()) {
    TextureFetch fetch;
    std::memcpy(fetch.dword, texture->desc, sizeof(fetch.dword));
    if (fetch.IsTexture()) {
      KnowGuestExtent(fetch, *texture);
      (void)ExtentClean(*texture, UINT64_MAX);  // harvest only
      texture->alias_proven_interval = CardsInterval() + 1;
    }
  } else {
    texture->alias_proven_interval = UINT64_MAX;
  }
}

HostTexture *GetResolveTextureLocked(u32 texture_va, plume::RenderFormat format, RenderScale scale,
                                     const d3d::TextureFetchConstant *header_format) {
  TextureFetch fetch;
  HostTexture *t = ResolveTarget(texture_va, format, scale, header_format, false, fetch);
  if (t) {
    ++t->resolves;  // tw2de: ResolveComposite copies again when it changes
    ++g_depth_epoch;  // tw2de: and a draw's memoised bindings of a composite (BindEffects::depth_source) go
  }
  return t;
}

HostTexture *GetDepthResolveTextureLocked(u32 texture_va, RenderScale scale,
                                          const d3d::TextureFetchConstant *header_format) {
  TextureFetch fetch;
  HostTexture *t =
      ResolveTarget(texture_va, kDepthResolveFormat, scale, header_format, true, fetch);
  if (!t)
    return nullptr;
  if (!t->words) {
    auto words = std::make_unique<HostTexture>();
    words->width = t->width;
    words->height = t->height;
    words->scale = t->scale;
    words->alloc_width = t->alloc_width;
    words->alloc_height = t->alloc_height;
    words->host_format = kDepthResolveWordsFormat;
    plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(
        t->alloc_width, t->alloc_height, 1, kDepthResolveWordsFormat);
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
    plume::RenderDevice *device = Video::Device();
    words->texture = device->createTexture(desc);
    if (!TextureCreated(words->texture.get())) {
      ReportDeviceLost(device);
      return nullptr;
    }
    words->texture->setName("renut depth resolve words");
    const plume::RenderTexture *targets[] = {t->texture.get(), words->texture.get()};
    t->depth_framebuffer = device->createFramebuffer(plume::RenderFramebufferDesc(targets, 2));
    if (!t->depth_framebuffer) {
      Video::RetireLocked(std::move(words->texture));
      return nullptr;
    }
    if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
      TransitionTextureLocked(words.get(), plume::RenderTextureLayout::COLOR_WRITE);
      cmd->discardTexture(words->texture.get());
    }
    t->words = std::move(words);
  }
  HostTexture *&words_entry = g_depth_words[fetch.BasePage()];
  if (words_entry != t) {
    words_entry = t;
    ++g_texture_epoch;  // tw2de (2026-10-19, render-thread proposal 3): DepthWordsSource's answer changes
  }
  ++g_depth_epoch;  // tw2de (2026-10-19): the words of this destination may change with this resolve
  ++t->resolves;
  return t;
}

namespace {

// Single-level color targets the host levels are drawn into (plume's barriers
// cover a whole texture, so a level cannot be drawn while level 0 of the same
// texture is sampled) and multisampled resolves staged in: a bare target
// (texture, layout, size) and its framebuffer, by format and size. Kept for
// reuse.
struct ScratchTarget {
  HostTexture target;
  std::unique_ptr<plume::RenderFramebuffer> framebuffer;
  // Its bindless slot, for the next level down to read (ScratchSlot).
  std::unique_ptr<plume::RenderTextureView> view;
  uint32_t slot = UINT32_MAX;
};

uint32_t ScratchSlot(ScratchTarget &scratch) {
  if (scratch.slot != UINT32_MAX)
    return scratch.slot;
  scratch.view = scratch.target.texture->createTextureView(
      plume::RenderTextureViewDesc::Texture2D(scratch.target.host_format));
  if (!scratch.view)
    return kInvalidDescriptor;
  scratch.slot = Video::AllocateTextureSlotLocked();
  if (scratch.slot != kInvalidDescriptor)
    Video::SetTextureSlotLocked(scratch.slot, scratch.target.texture.get(), scratch.view.get());
  return scratch.slot;
}
std::unordered_map<uint64_t, std::unique_ptr<ScratchTarget>> g_scratch_targets;
// Build 625: the level pipelines live in the utility registry (video.cpp),
// by render target format, compiled on a worker instead of at first use.

ScratchTarget *GetScratchTarget(plume::RenderFormat format, uint32_t width, uint32_t height) {
  const uint64_t key = uint64_t(format) << 40 | uint64_t(width) << 20 | height;
  auto &entry = g_scratch_targets[key];
  if (entry)
    return entry.get();
  auto scratch = std::make_unique<ScratchTarget>();
  HostTexture &t = scratch->target;
  plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(width, height, 1, format);
  desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  plume::RenderDevice *device = Video::Device();
  t.texture = device->createTexture(desc);
  if (!TextureCreated(t.texture.get())) {
    t.texture.reset();
    ReportDeviceLost(device);
    return nullptr;
  }
  t.texture->setName("renut scratch target");
  t.host_format = format;
  t.width = t.alloc_width = width;
  t.height = t.alloc_height = height;
  // Build 622: a real view_desc, so FrontIdentitySlotLocked (Level0Slot)
  // can sample the scratch target (the MSAA exp-bias staging read in
  // draw.cpp). Was default-constructed and unused for scratch targets.
  t.view_desc = plume::RenderTextureViewDesc::Texture2D(format);
  const plume::RenderTexture *targets[] = {t.texture.get()};
  scratch->framebuffer = device->createFramebuffer(plume::RenderFramebufferDesc(targets, 1));
  if (!scratch->framebuffer) {
    Video::RetireLocked(std::move(t.texture));
    return nullptr;
  }
  // Like a resolve destination, defined before anything writes part of it.
  if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
    TransitionTextureLocked(&t, plume::RenderTextureLayout::COLOR_WRITE);
    cmd->discardTexture(t.texture.get());
  }
  entry = std::move(scratch);
  return entry.get();
}

plume::RenderPipeline *MipPipeline(plume::RenderFormat format) {
  auto &s = State();
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.utility_layout.get();
  desc.vertexShader = s.present_vs.get();
  desc.pixelShader = s.texture_mip_ps.get();
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = format;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  // Build 625: Pending returns nullptr and MakeResolveMipsLocked leaves the
  // levels for the next resolve, which asks again; level 0 is untouched.
  detail::UtilityPipelineResult result;
  plume::RenderPipeline *pipeline = detail::UtilityGraphicsPipelineLocked(
      s, detail::UtilityPipelineKey(detail::kUtilityMip, uint32_t(format)), desc,
      "renut texture mip", &result);
  if (!pipeline && result == detail::UtilityPipelineResult::Failed)
    RGPU_ERROR("Texture mip pipeline creation failed (format {})", uint32_t(format));
  return pipeline;
}

// Level 0 of 't' without the fetch swizzle, in the texture table.
uint32_t Level0Slot(HostTexture &t) {
  if (t.level0_slot != UINT32_MAX)
    return t.level0_slot;
  plume::RenderTextureViewDesc desc = t.view_desc;
  desc.mipSlice = 0;
  desc.mipLevels = 1;
  desc.componentMapping = plume::RenderComponentMapping();
  t.level0_view = t.texture->createTextureView(desc);
  if (!t.level0_view)
    return kInvalidDescriptor;
  t.level0_slot = Video::AllocateTextureSlotLocked();
  if (t.level0_slot != kInvalidDescriptor)
    Video::SetTextureSlotLocked(t.level0_slot, t.texture.get(), t.level0_view.get(), HeapForTexture(t));
  return t.level0_slot;
}

} // namespace

// tw2de (2026-12-23, black menu): level 0 through an identity component mapping, for scan-out.
// The front buffer's own slot carries the guest fetch swizzle; a swizzle with ZERO in RGB would
// scan out black however bright the resolve left it, and the checker/movie overrides (their own
// identity textures) never proved this view. Returns kInvalidDescriptor when it cannot be made.
uint32_t FrontIdentitySlotLocked(HostTexture &t) { return Level0Slot(t); }

HostTexture *ResolveStagingLocked(const HostTexture *dest) {
  ScratchTarget *scratch = GetScratchTarget(dest->host_format, dest->alloc_width, dest->alloc_height);
  return scratch ? &scratch->target : nullptr;
}

// tw2de direct-rt: a dedicated single-sample target the final RT is
// copied into for scan-out (MSAA sample 0, or the present snapshot of a
// single-sample RT). Dedicated, not GetScratchTarget's shared scratch:
// mip generation and resolve staging reuse that target by format/size
// and could overwrite the picture between present and scan-out. Kept
// for reuse by format/size/buffer; identity view, no guest fetch
// swizzle. 'buffer' (0/1, tw2_present_snapshot.h) double-buffers the
// staging: consecutive presents copy into different textures, so a
// scan-out still executing never shares its texture with the next
// present's copy.
HostTexture *DirectPresentTargetLocked(plume::RenderFormat format, uint32_t width,
                                       uint32_t height, uint32_t &slot, uint32_t buffer) {
  slot = UINT32_MAX;
  if (!width || !height || format == plume::RenderFormat::UNKNOWN)
    return nullptr;
  static std::unordered_map<uint64_t, std::unique_ptr<HostTexture>> targets;
  const uint64_t key = uint64_t(buffer & 1u) << 56 | uint64_t(format) << 40 |
                       uint64_t(width) << 20 | height;
  auto &entry = targets[key];
  if (!entry) {
    auto target = std::make_unique<HostTexture>();
    plume::RenderTextureDesc desc =
        plume::RenderTextureDesc::Texture2D(width, height, 1, format);
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
    plume::RenderDevice *device = Video::Device();
    target->texture = device->createTexture(desc);
    if (!TextureCreated(target->texture.get())) {
      target->texture.reset();
      ReportDeviceLost(device);
      return nullptr;
    }
    target->texture->setName("renut direct present target");
    target->dimension = TextureDimension::Tex2D;
    target->host_format = format;
    target->width = target->alloc_width = width;
    target->height = target->alloc_height = height;
    target->render_target = true;
    target->view_desc = plume::RenderTextureViewDesc::Texture2D(format);
    target->view = target->texture->createTextureView(target->view_desc);
    if (!target->view)
      return nullptr;
    target->slot = Video::AllocateTextureSlotLocked();
    if (target->slot == kInvalidDescriptor)
      return nullptr;
    Video::SetTextureSlotLocked(target->slot, target->texture.get(), target->view.get());
    entry = std::move(target);
  }
  slot = entry->slot;
  return entry.get();
}

// Mandate 1231f (GPU, default ON, escape tw2-no-genmips-clear-load.txt):
// gen-mips utility draws that cover their whole target level (sidecar
// every level, scratch/direct when the region is the full level) began
// loadOp LOAD of that level to overwrite every texel. A full clear
// recorded first rides the begin as loadOp CLEAR (plume clear-load,
// as present 681 / resolve 1231f); the value never survives the draw.
// Partial regions keep the old path exactly: texels outside the region
// (shared scratch holds other textures' texels there) are untouched.
// The framebuffer width is the base level's, so a no-rect clear is a
// deferred pending clear of the attachment view (that mip level /
// slice) only. Counter prices engagement either way.
static bool Tw2GenMipsClearLoadOff() {
  static int8_t state = 0;
  if (state)
    return state > 0;
  const bool off = TW2_FlagFilePresent("tw2-no-genmips-clear-load.txt");
  state = off ? 1 : -1;
  TW2_PortLog(off ? "[genmips-clear] OFF (tw2-no-genmips-clear-load.txt)"
                  : "[genmips-clear] ON (escape tw2-no-genmips-clear-load.txt)");
  return off;
}
static void Tw2GenMipsFullCoverClear(plume::RenderCommandList *cmd, uint32_t width, uint32_t height,
                                     plume::RenderFormat format) {
  if (Tw2GenMipsClearLoadOff())
    return;
  cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
  static std::atomic<uint64_t> levels{0}, bytes{0};
  const uint64_t n = levels.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint64_t total =
      bytes.fetch_add(uint64_t(width) * height * plume::RenderFormatSize(format),
                      std::memory_order_relaxed);
  if (n <= 2 || n % 4096 == 0) {
    char line[176];
    std::snprintf(line, sizeof(line),
                  "[genmips-clear] %llu full-cover mip levels began loadOp CLEAR "
                  "(~%llu MB load avoided, pre-UBWC)",
                  (unsigned long long)n, (unsigned long long)(total >> 20));
    TW2_PortLog(line);
  }
}
// tw2de (2026-11-08): the levels drawn straight into the texture's own levels (HostTexture::MipTarget): each level a
// target of a view of that level, read by the next one through a sampled view of it. False: not possible (the scratch
// path is used).
bool UpdateResolveMipsDirectLocked(HostTexture &t, const plume::RenderRect &rect, plume::RenderPipeline *pipeline,
                                   uint32_t source_slot) {
  auto &s = State();
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  const uint32_t count = std::min(t.extra_levels, uint32_t(kMaxExtraLevels));
  if (!cmd || !count || !t.render_target)
    return false;
  if (t.mip_targets.size() < count + 1)
    t.mip_targets.resize(count + 1);
  for (uint32_t level = 1; level <= count; ++level) {
    HostTexture::MipTarget &m = t.mip_targets[level];
    if (m.framebuffer)
      continue;
    plume::RenderTextureViewDesc desc = t.view_desc;
    desc.mipSlice = level;
    desc.mipLevels = 1;
    desc.componentMapping = plume::RenderComponentMapping();
    m.view = t.texture->createTextureView(desc);
    if (!m.view)
      return false;
    const plume::RenderTexture *targets[] = {t.texture.get()};
    const plume::RenderTextureView *views[] = {m.view.get()};
    plume::RenderFramebufferDesc fd(targets, 1);
    fd.colorAttachmentViews = views;
    m.framebuffer = s.device->createFramebuffer(fd);
    if (!m.framebuffer)
      return false;
    m.slot = level < count ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
    if (m.slot != kInvalidDescriptor && m.slot != UINT32_MAX)
      Video::SetTextureSlotLocked(m.slot, t.texture.get(), m.view.get(), HeapForTexture(t));
  }
  // Level 0 written (the resolve) before it is read.
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::SHADER_READ));
  const int32_t align = 1 << count;
  const plume::RenderRect aligned(rect.left & ~(align - 1), rect.top & ~(align - 1),
                                  (rect.right + align - 1) & ~(align - 1), (rect.bottom + align - 1) & ~(align - 1));
  uint32_t source = source_slot;
  for (uint32_t level = 1; level <= count; ++level) {
    const int32_t span = 1 << level;
    const uint32_t width = std::max(1u, t.alloc_width >> level);
    const uint32_t height = std::max(1u, t.alloc_height >> level);
    const plume::RenderRect region(std::min(aligned.left >> level, int32_t(width)),
                                   std::min(aligned.top >> level, int32_t(height)),
                                   std::min((aligned.right + span - 1) >> level, int32_t(width)),
                                   std::min((aligned.bottom + span - 1) >> level, int32_t(height)));
    if (region.right <= region.left || region.bottom <= region.top || source == kInvalidDescriptor)
      break;
    if (level > 1)  // the level above, drawn just now, is read
      cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                    plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::SHADER_READ));
    cmd->setFramebuffer(t.mip_targets[level].framebuffer.get());
    if (region.left == 0 && region.top == 0 && region.right == int32_t(width) &&
        region.bottom == int32_t(height))
      Tw2GenMipsFullCoverClear(cmd, width, height, t.host_format);  // mandate1231f
    cmd->setGraphicsPipelineLayout(s.utility_layout.get());
    cmd->setPipeline(pipeline);
    cmd->setGraphicsDescriptorSet(UtilityTextureSetLocked(s), 0);
    cmd->setGraphicsDescriptorSet(UtilitySamplerSetLocked(s), 1);
    cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(width), float(height)));
    cmd->setScissors(region);
    UtilityPush push{};
    push.scale[0] = push.scale[1] = 1.0f;
    push.texture_index = source;
    push.sampler_index = kPointClampSamplerSlot;
    push.param0 = 2.0f;
    cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    cmd->drawInstanced(3, 1, 0, 0);
    source = t.mip_targets[level].slot;
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::SHADER_READ));
  t.layout = plume::RenderTextureLayout::SHADER_READ;
  return true;  // (the callers bind their own targets, layout and pipeline again, as after the scratch path)
}

namespace {
void MakeResolveMipsLocked(HostTexture *texture, const plume::RenderRect &rect);
}  // namespace

uint32_t PendingMipsLocked() { return g_mips_pending; }

void UpdateResolveMipsLocked(HostTexture *texture, const plume::RenderRect &rect) {
  static const bool lazy = REXCVAR_GET(tw2de_lazy_resolve_mips);
  if (!texture || !texture->extra_levels)
    return;
  if (!lazy || !IsDeko3D()) {
    MakeResolveMipsLocked(texture, rect);
    return;
  }
  HostTexture &t = *texture;
  if (!t.mips_pending_set) {
    t.mips_pending = rect;
    t.mips_pending_set = true;
    ++g_mips_pending;
  } else {
    t.mips_pending.left = std::min(t.mips_pending.left, rect.left);
    t.mips_pending.top = std::min(t.mips_pending.top, rect.top);
    t.mips_pending.right = std::max(t.mips_pending.right, rect.right);
    t.mips_pending.bottom = std::max(t.mips_pending.bottom, rect.bottom);
  }
}

bool MakePendingMipsLocked(u32 texture_va, uint32_t target_width) {
  if (!g_mips_pending || !texture_va || !target_width)
    return false;
  const auto it = g_textures.find(texture_va);
  if (it == g_textures.end() || !it->second)
    return false;
  HostTexture &t = *it->second;
  if (!t.mips_pending_set || target_width * 5 > t.alloc_width * 4)
    return false;  // nothing waiting, or sampled at (about) its size
  t.mips_pending_set = false;
  --g_mips_pending;
  MakeResolveMipsLocked(&t, t.mips_pending);
  return true;
}

namespace {
void MakeResolveMipsLocked(HostTexture *texture, const plume::RenderRect &rect) {
  auto &s = State();
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!texture || !texture->texture || !texture->extra_levels || !cmd || !s.texture_mip_ps)
    return;
  HostTexture &t = *texture;
  plume::RenderPipeline *pipeline = MipPipeline(t.host_format);
  const uint32_t source_slot = Level0Slot(t);
  if (!pipeline || source_slot == kInvalidDescriptor)
    return;
  static const uint32_t kProfileLabel = gpu_profile::Label("resolve host mip levels");
  gpu_profile::Mark(s, kProfileLabel);
  if (IsDeko3D() && UpdateResolveMipsDirectLocked(t, rect, pipeline, source_slot))
    return;

  // Each level is the 2x2 box of the one above: level 1 of level 0, the rest
  // of the previous level's scratch target. The rect is first widened to
  // whole texels of the smallest level, so each level's region is exactly
  // what the next one reads (the scratch targets are shared, and hold other
  // textures' texels outside what was drawn now).
  struct Level {
    ScratchTarget *scratch;
    plume::RenderRect region;
  };
  Level levels[kMaxExtraLevels] = {};
  const uint32_t count = std::min(t.extra_levels, uint32_t(std::size(levels)));
  const int32_t align = 1 << count;
  const plume::RenderRect aligned(rect.left & ~(align - 1), rect.top & ~(align - 1),
                                  (rect.right + align - 1) & ~(align - 1),
                                  (rect.bottom + align - 1) & ~(align - 1));
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
  uint32_t source = source_slot;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t level = i + 1;
    const int32_t span = 1 << level;
    const uint32_t width = std::max(1u, t.alloc_width >> level);
    const uint32_t height = std::max(1u, t.alloc_height >> level);
    Level &l = levels[i];
    l.region = plume::RenderRect(std::min(aligned.left >> level, int32_t(width)),
                                 std::min(aligned.top >> level, int32_t(height)),
                                 std::min((aligned.right + span - 1) >> level, int32_t(width)),
                                 std::min((aligned.bottom + span - 1) >> level, int32_t(height)));
    if (l.region.right <= l.region.left || l.region.bottom <= l.region.top)
      break;
    l.scratch = GetScratchTarget(t.host_format, width, height);
    if (!l.scratch || source == kInvalidDescriptor) {
      l.scratch = nullptr;
      break;
    }
    if (i > 0) {
      // The level above, drawn just now, is read.
      TransitionTextureLocked(&levels[i - 1].scratch->target, plume::RenderTextureLayout::SHADER_READ);
    }
    TransitionTextureLocked(&l.scratch->target, plume::RenderTextureLayout::COLOR_WRITE);
    cmd->setFramebuffer(l.scratch->framebuffer.get());
    if (l.region.left == 0 && l.region.top == 0 && l.region.right == int32_t(width) &&
        l.region.bottom == int32_t(height))
      Tw2GenMipsFullCoverClear(cmd, width, height, t.host_format);  // mandate1231f
    cmd->setGraphicsPipelineLayout(s.utility_layout.get());
    cmd->setPipeline(pipeline);
    cmd->setGraphicsDescriptorSet(UtilityTextureSetLocked(s), 0);
    cmd->setGraphicsDescriptorSet(UtilitySamplerSetLocked(s), 1);
    // Pixel coordinates are texels of the level.
    cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(width), float(height)));
    cmd->setScissors(l.region);
    UtilityPush push{};
    push.scale[0] = push.scale[1] = 1.0f;
    push.texture_index = source;
    push.sampler_index = kPointClampSamplerSlot;
    push.param0 = 2.0f;
    cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    cmd->drawInstanced(3, 1, 0, 0);
    source = ScratchSlot(*l.scratch);
  }

  // tw2de (2026-11-08): one barrier for the texture and every scratch level (a copy barrier is a full one on deko3d:
  // one per level kept the GPU idle between the copies; "resolve host mip levels" was 9.3 ms a frame with the
  // post-processing at 1920x1080).
  {
    plume::RenderTextureBarrier barriers[kMaxExtraLevels + 1];
    uint32_t n = 0;
    if (t.layout != plume::RenderTextureLayout::COPY_DEST) {
      barriers[n++] = plume::RenderTextureBarrier(t.texture.get(), plume::RenderTextureLayout::COPY_DEST);
      t.layout = plume::RenderTextureLayout::COPY_DEST;
    }
    for (uint32_t i = 0; i < count; ++i) {
      HostTexture *scratch = levels[i].scratch ? &levels[i].scratch->target : nullptr;
      if (scratch && scratch->layout != plume::RenderTextureLayout::COPY_SOURCE) {
        barriers[n++] = plume::RenderTextureBarrier(scratch->texture.get(), plume::RenderTextureLayout::COPY_SOURCE);
        scratch->layout = plume::RenderTextureLayout::COPY_SOURCE;
      }
    }
    if (n)
      cmd->barriers(plume::RenderBarrierStage::COPY, barriers, n);
  }
  {
    // tw2de (2026-11-08, diagnostic with renut_gpu_profile): how many level chains a frame, of which sizes.
    static uint64_t calls = 0, levels_made = 0;
    static std::map<std::pair<uint32_t, uint32_t>, uint32_t> sizes;
    static auto last = std::chrono::steady_clock::now();
    static uint64_t last_frame = g_frame;
    ++calls;
    levels_made += count;
    ++sizes[{t.alloc_width, t.alloc_height}];
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
      const uint64_t frames = std::max<uint64_t>(g_frame - last_frame, 1);
      std::string list;
      for (const auto &[wh, c] : sizes)
        list += fmt::format(" {}x{}: {:.1f}", wh.first, wh.second, double(c) / double(frames));
      static const bool report = REXCVAR_GET(renut_gpu_profile) > 0.0;
      if (report)
        RGPU_INFO("[mips] {:.1f} level chains a frame ({:.1f} levels), by texture size:{}",
                  double(calls) / double(frames), double(levels_made) / double(frames), list);
      calls = levels_made = 0;
      sizes.clear();
      last = now;
      last_frame = g_frame;
    }
  }
  for (uint32_t i = 0; i < count; ++i) {
    const Level &l = levels[i];
    if (!l.scratch)
      continue;
    const plume::RenderBox box(l.region.left, l.region.top, l.region.right, l.region.bottom);
    cmd->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(t.texture.get(), i + 1, 0),
        plume::RenderTextureCopyLocation::Subresource(l.scratch->target.texture.get()),
        uint32_t(l.region.left), uint32_t(l.region.top), 0, &box);
  }
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
}

// Build 636 (gen-mips sidecar): guest world textures declare one level
// (header Min/MaxMipLevel 0..0; 628 [mip-state]: 76.7% of binds carry a
// MipPage, host mip_levels 1, sampler LOD 0..0), so fence/tree/rock
// detail and normal/specular sparkle alias at every distance; the 634
// aniso floor cannot fix minification without levels to tap. This
// generates the chain the guest never declared, in a decoded sidecar
// (BC cannot be a render target), with the same texture_mip_ps box
// shader the resolve host levels use: param0 1 is an exact texelFetch
// copy (level 0, bit-identical texels), param0 2 the 2x2 box below.
// Safety shape, all default-on with escape tw2-no-gen-mips.txt:
//  - generation gate: Tex2D, not stacked/render-target/gpu-written/
//    dynamic/lock-driven/empty, power-of-two 256..1024 largest side,
//    smallest >= 64, wrap/mirror both axes (menu atlases clamp and
//    never qualify), linear min/mag, MipFilter not BaseMap/Point,
//    host format BC1, BC4_UNORM or R8 only (build 644 hardening:
//    BC5/R8G8 normal sidecars excluded - box averaging flattens the
//    normal; BC2/BC3 excluded - box-averaged alpha erodes cutout at
//    distance; signed variants excluded as before).
//  - caps: 96 MiB resident sidecars (RGBA8 1024^2 chain = 5.3 MiB);
//    past the cap the idlest sidecar (>600 frames unbound) retires,
//    else the bind falls back to the guest texture, never fails.
//  - budget: <=2 generations and <=8 MiB generated per frame, so area
//    entry spreads over frames instead of hitching; deferred binds
//    sample the guest level until their chain lands.
//  - identity: the sidecar stores identity components and is sampled
//    through SlotForSwizzle with the bind's effective swizzle, exactly
//    like the guest texture; content_hash mismatch (streaming refill)
//    binds the guest texture until regeneration, never a stale chain.
//  - sampler identity: TextureBinding::gen_levels reaches
//    SamplerSlotLocked's memo and opens maxLOD; the g_samplers key is
//    desc-derived (min/max LOD included), so gen and plain binds of
//    the same fetch words cannot share a sampler by accident.
constexpr uint64_t kGenMipsCapBytes = 96ull << 20;
constexpr uint32_t kGenMipsPerFrame = 2;
constexpr uint64_t kGenMipsBytesPerFrame = 8ull << 20;
// Mandate 1231f (gen-mips convergence, default ON, escape
// tw2-no-gen-mips-fast.txt restores the constants above): the budget
// was sized when only BC1/BC4/R8 qualified. After 652-681 the
// admitted population is most of the world diffuse/normal/alpha
// set, but generation still lands 2 chains/frame -- at the device's
// ~12 new images/sec that is ~24 chains/sec, so an area entry with
// ~100 world textures shows LOD-0 checker for seconds after the
// camera arrives, and the 96 MiB cap with a 600-frame idle gate
// (~50s at that rate) can refuse new chains for the whole visit
// once resident. Double the per-frame budget, raise the resident
// cap to 144 MiB, and retire sidecars idle 240 frames. Generation
// is a handful of fullscreen-of-texture box draws; the byte budget
// still bounds the entry hitch, and every deferral/cap refusal now
// counts itself ([gen-mips-budget]) instead of returning silently.
bool GenMipsFast() {
  static const bool fast = !TW2_FlagFilePresent("tw2-no-gen-mips-fast.txt");
  return fast;
}

plume::RenderFormat GenMipsSidecarFormat(plume::RenderFormat host) {
  using F = plume::RenderFormat;
  switch (host) {
  case F::BC1_UNORM:
  case F::BC3_UNORM:  // build 652: single-level BaseMap BC3 only (gate below)
  case F::BC2_UNORM:  // mandate 1231c: single-level BC2 only (gate below)
    return F::R8G8B8A8_UNORM;
  case F::BC4_UNORM:
  case F::R8_UNORM:
    return F::R8_UNORM;
  case F::R8G8_UNORM:
  case F::R8G8B8A8_UNORM:
    // work733 semantic admission: uncompressed 8-bit UNORM hosts are
    // their own sidecar. Level 0 is the exact texelFetch copy through
    // Level0Slot's identity component mapping ((r,g,0,1) / (r,g,b,a)
    // written back to the same format), and binds re-apply the guest
    // swizzle via SlotForSwizzle on the sidecar, whose
    // view_swap_red_blue is false -- the semantic gate below therefore
    // requires !t.view_swap_red_blue, so stored order is guest order.
    // Signed SNORM hosts stay UNKNOWN: the box shader writes floats
    // and a UNORM sidecar would clamp negative texels (not identity);
    // depth/float hosts (R32_FLOAT etc.) stay UNKNOWN likewise.
    return host;
  case F::BC5_UNORM:
    // Mandate 1231 checker/spec: single-level DXN/BC5 normals get an
    // R8G8 chain (gate in GenMipsSlotLocked). BC5 samples as (r,g,0,1)
    // and R8G8 stores exactly (r,g), so level 0 is identity and the
    // bind swizzle sees the same components as the guest texture.
    return F::R8G8_UNORM;
  // Build 644: BC2 (alpha erosion) fell through to UNKNOWN then; the
  // 652-654 BC3 admissions accepted the same bounded erosion (5-level
  // cap, alpha-mask excluded) for the diffuse class, and BC2's explicit
  // 4-bit alpha is the foliage/net class, so 1231c admits it through
  // the same gate (escape tw2-no-gen-mips-bc2.txt). BC5 was excluded
  // then for
  // normal flattening; see the normal gate below for why the chain is
  // now admitted (box-averaged direction, capped levels, escape).
  // Build 652 admits BC3 only through the BaseMap gate in
  // GenMipsSlotLocked; non-BaseMap BC3 keeps the guest level there.
  default:
    return F::UNKNOWN;
  }
}

void RetireGenMipsLocked(HostTexture &owner) {
  if (!owner.gen_mips)
    return;
  g_gen_mips_bytes -= std::min(g_gen_mips_bytes, owner.gen_mips_bytes);
  Retire(*owner.gen_mips);
  owner.gen_mips.reset();
  owner.gen_mips_hash = 0;
  owner.gen_mips_levels = 0;
  owner.gen_mips_bytes = 0;
  ++g_texture_epoch;  // bindings made through the sidecar are stale
}

uint32_t GenMipsSlotLocked(HostTexture &t, const TextureFetch &device_fetch, u32 eff_swizzle,
                           BindEffects *fx, bool alpha_mask, uint32_t &levels_out) {
  levels_out = 0;
  // Build 644: gen-mips default ON (638 gated it opt-in before any
  // device test; 642's far field is still contrast-compressed haze
  // with no mip chain to tap, and aniso cannot fix minification
  // without levels). Hardened first: BC5/R8G8 normals and BC2/BC3
  // alpha formats excluded above, caps/budget/identity unchanged.
  // Escape tw2-no-gen-mips.txt restores the guest level whole;
  // tw2-gen-mips.txt is no longer needed.
  static const bool no_gen_mips = TW2_FlagFilePresent("tw2-no-gen-mips.txt");
  // Build 652 (post-650 checker): the single-level population the 650
  // log named -- fmt20 (BC3) 256x256/128x128, filt 1/1/2 BaseMap, no
  // guest chain -- was excluded twice over (BaseMap early-return and
  // the BC3 format exclusion), so it samples LOD 0..0 forever. Admit
  // exactly that class: guest fmt20, host BC3, BaseMap, single-level
  // (mip_levels gate below). Alpha-mask binds stay excluded above, the
  // chain stops at 16px (levels cap below) to bound alpha erosion,
  // and every generation/rejection is logged per VA. Escape:
  // tw2-no-gen-mips.txt (whole sidecar) as before.
  const bool basemap_bc3 = device_fetch.MipFilter() == TextureFilter::BaseMap &&
                           t.host_format == plume::RenderFormat::BC3_UNORM &&
                           u32(t.guest_format) == 20u && t.mip_levels == 1;
  // Build 653 (checker beyond 652): 652 admitted only BC3 BaseMap and
  // kept the wrap/mirror gate, so the terrain-splat diffuse class the
  // 648 census named (fetch0 fmt18/BC1 512x512 linear/CLAMP/BaseMap)
  // is still excluded twice over when single-level, and a clamp BC3
  // ground bind is REJECTED by the address gate alone. Admit the
  // BaseMap diffuse pair (fmt18 BC1 >=256 in the gate below, fmt20
  // BC3 >=128 as 652) and waive wrap/mirror for that class only:
  // address mode does not change what a generated chain contains,
  // and the sampler keeps the guest clamp. Point-filtered binds
  // (splat index map) still fail the filter gate. Escape
  // tw2-no-gen-mips-basemap.txt restores 652 exactly;
  // tw2-no-gen-mips.txt still kills the whole sidecar.
  static const bool no_basemap_gen = TW2_FlagFilePresent("tw2-no-gen-mips-basemap.txt");
  const bool basemap_bc1 = !no_basemap_gen &&
                           device_fetch.MipFilter() == TextureFilter::BaseMap &&
                           t.host_format == plume::RenderFormat::BC1_UNORM &&
                           u32(t.guest_format) == 18u && t.mip_levels == 1;
  const bool basemap_diffuse = basemap_bc3 || basemap_bc1;
  // Build 654 (checker/far beyond 653): two diffuse classes still
  // sample LOD 0..0 forever. (a) Single-level BC3 sampled with a
  // linear mip filter: BC1 linear was admitted in 636, BC3 linear
  // was excluded only by the pre-652 alpha-erosion fear that 652/653
  // already accepted for BaseMap BC3 with the 5-level cap -- the
  // same cap bounds it here, alpha-mask binds stay excluded, and
  // the >=256 gate below keeps menu-size BC3 out. (b) Clamp-addressed
  // BC1/BC3 diffuse >=512 sampled linear/BaseMap: the wrap/mirror
  // gate was a menu-atlas proxy, but sidecar level 0 is an exact
  // texel copy, so a magnified menu bind is bit-identical and only
  // true minification (far ground) ever taps the generated levels.
  // Escape tw2-no-gen-mips-wide.txt restores 653 exactly;
  // tw2-no-gen-mips.txt still kills the whole sidecar.
  static const bool no_wide_gen = TW2_FlagFilePresent("tw2-no-gen-mips-wide.txt");
  const bool bc3_linear = !no_wide_gen &&
                          device_fetch.MipFilter() != TextureFilter::BaseMap &&
                          device_fetch.MipFilter() != TextureFilter::Point &&
                          t.host_format == plume::RenderFormat::BC3_UNORM &&
                          u32(t.guest_format) == 20u && t.mip_levels == 1;
  const bool wide_diffuse = basemap_diffuse || bc3_linear;
  // Mandate 1231 checker/spec (normal gen-mips, default ON): the last
  // large single-level class still sampling LOD 0..0 is DXN/BC5 normal
  // maps -- excluded in 644 because box averaging flattens the normal.
  // That flattening is the standard mip behaviour for normals (the
  // averaged direction is what a minified footprint should shade with;
  // the guest shader renormalises), and LOD 0 at distance is strictly
  // worse: full-frequency normal detail aliases into specular sparkle
  // and checker-scale shimmer on rock/armour. Admit single-level BC5
  // through the same safety gates as diffuse (linear filters, PoT
  // 256..1024, wrap/mirror or the >=512 clamp waiver below, alpha-mask
  // binds excluded, chain capped at 5 levels like wide diffuse).
  // Escape tw2-no-gen-mips-normal.txt restores the guest level whole;
  // tw2-no-gen-mips.txt still kills the whole sidecar.
  static const bool no_normal_gen = TW2_FlagFilePresent("tw2-no-gen-mips-normal.txt");
  const bool normal_bc5 = !no_normal_gen && !no_wide_gen &&
                          device_fetch.MipFilter() != TextureFilter::Point &&
                          t.host_format == plume::RenderFormat::BC5_UNORM &&
                          t.mip_levels == 1;
  // Mandate 1231c checker/alpha-net (default ON): BC2/DXT3 explicit-
  // alpha diffuse is the last alpha class still sampling LOD 0..0
  // forever (GenMipsSidecarFormat returned UNKNOWN for it since 644,
  // while BC3 diffuse was admitted in 652-654 under a 5-level cap).
  // A minified alpha net with no chain is checker shimmer by
  // construction; the same cap bounds alpha erosion here, alpha-mask
  // binds stay excluded, level 0 is the exact texel copy. Escape
  // tw2-no-gen-mips-bc2.txt restores the guest level whole;
  // tw2-no-gen-mips-wide.txt also disables it (it is a wide-diffuse
  // widening), tw2-no-gen-mips.txt kills the whole sidecar.
  static const bool no_bc2_gen = TW2_FlagFilePresent("tw2-no-gen-mips-bc2.txt");
  const bool bc2_diffuse = !no_bc2_gen && !no_wide_gen &&
                           device_fetch.MipFilter() != TextureFilter::Point &&
                           t.host_format == plume::RenderFormat::BC2_UNORM &&
                           t.mip_levels == 1;
  // Round691 texture-streaming audit (default ON): BC4/R8 single-
  // channel (spec/detail/height) was admitted for linear mip binds
  // since 636 but a BaseMap bind of the same texture hit the early
  // return below silently -- no rejection line, LOD 0..0 forever,
  // exactly the grazing-spec checker class. The R8 sidecar and the
  // plain-mean generation already exist; admit BaseMap BC4/R8
  // through the same safety gates (alpha-mask excluded above the
  // gate, point binds excluded by the point guard, size/address
  // gates below unchanged). Signed BC4_SNORM/BC5_SNORM stay out:
  // an UNORM sidecar would clamp negative texels, not identity --
  // the rejection census below names them instead. Escape
  // tw2-no-gen-mips-basemap-single.txt restores the silent reject;
  // tw2-no-gen-mips.txt still kills the whole sidecar.
  static const bool no_basemap_single_gen =
      TW2_FlagFilePresent("tw2-no-gen-mips-basemap-single.txt");
  const bool basemap_single = !no_basemap_single_gen && !no_wide_gen &&
                              device_fetch.MipFilter() == TextureFilter::BaseMap &&
                              (t.host_format == plume::RenderFormat::BC4_UNORM ||
                               t.host_format == plume::RenderFormat::R8_UNORM) &&
                              t.mip_levels == 1;
  // work733 semantic gen-mips admission (default ON, escape
  // tw2-no-gen-mips-semantic.txt; tw2-no-gen-mips-wide.txt also
  // disables it, like every post-654 widening, and
  // tw2-no-gen-mips.txt kills the whole sidecar): admission by
  // sampling semantics instead of another guest-format whitelist
  // entry. A single-level Tex2D sampled with linear min/mag and a
  // BaseMap or linear mip filter is being minified with no chain to
  // tap; if its host format has an identity sidecar (above), the
  // generated chain is the same treatment BC/R8 classes already get.
  // Correction to the work731 premise: guest fmt2/Fmt8 host 50 IS
  // R8_UNORM, its sidecar was never UNKNOWN, and basemap_single
  // above already admits its BaseMap binds (linear R8 since 636);
  // the 694 checker-mip fmt2 lines are first-bind census entries
  // (point binds, budget deferral, or a transient changes/dynamic
  // gate), not a format exclusion. The new population is therefore
  // only the identity hosts no class admitted: R8G8_UNORM (guest
  // Fmt8_8 / CTX1-decoded) and R8G8B8A8_UNORM (guest Fmt8_8_8_8
  // family and packed formats expanded to RGBA8). R8 is named in
  // the predicate for completeness but semantic_only below excludes
  // every already-governed class, so the basemap-single/wide
  // escapes keep restoring their exact behaviour for R8/BC binds.
  // Excluded by construction: point-filtered binds (index/LUT data;
  // the point guard below also returns whole), guest depth
  // (Fmt24_8/24_8_Float), float/fixed data formats, luminance/alpha
  // variants (Fmt8_A/Fmt8_B/Fmt16), signed hosts (SNORM sidecar
  // UNKNOWN above), alpha-mask binds (early return), and anything
  // the generation gate below rejects (stacked/dynamic/changes/
  // lock/hash0/NPOT/size/address) -- semantic admission only
  // removes the format/BaseMap exclusion, it waives no safety gate.
  // Size floor 256 (not the 128 wrap/small widenings): uncompressed
  // RGBA8 at 128 is UI/atlas-shaped, and its chain costs 4x the
  // bytes of the BC classes the small widening priced. Class cap 6
  // levels like wide diffuse bounds RGBA8 alpha erosion; RGBA8
  // levels generate linear-light alpha-weighted (1231g), R8G8/R8
  // plain mean (data). Budget/cap below are the existing
  // hash/gen-mips budget whole: per-frame chains+bytes, resident
  // cap with idlest retire, defer-never-fail.
  static const bool no_semantic_gen =
      TW2_FlagFilePresent("tw2-no-gen-mips-semantic.txt");
  const uint32_t semantic_guest = u32(t.guest_format);
  const bool semantic_data_guest =
      semantic_guest == 8u || semantic_guest == 9u ||    // Fmt8_A/B
      semantic_guest == 22u || semantic_guest == 23u ||  // depth
      semantic_guest == 24u ||                           // Fmt16 luminance
      (semantic_guest >= 30u && semantic_guest <= 38u) ||  // float/fixed
      semantic_guest == 57u;                             // 32_32_32 float
  const bool semantic_gen =
      !no_semantic_gen && !no_wide_gen && t.mip_levels == 1 &&
      t.dimension == TextureDimension::Tex2D && !t.view_swap_red_blue &&
      !semantic_data_guest &&
      (t.host_format == plume::RenderFormat::R8_UNORM ||
       t.host_format == plume::RenderFormat::R8G8_UNORM ||
       t.host_format == plume::RenderFormat::R8G8B8A8_UNORM) &&
      device_fetch.MinFilter() != TextureFilter::Point &&
      device_fetch.MagFilter() != TextureFilter::Point &&
      device_fetch.MipFilter() != TextureFilter::Point &&
      std::max(t.width, t.height) >= 256;
  // !override_diffuse is implied, not spelled: semantic_gen requires
  // mip_levels == 1 and override_diffuse (declared below) requires
  // mip_levels > 1, so the two can never both hold.
  const bool semantic_only = semantic_gen && !basemap_diffuse && !bc3_linear &&
                             !normal_bc5 && !bc2_diffuse && !basemap_single &&
                             t.host_format != plume::RenderFormat::R8_UNORM;
  // Mandate 1231c checker (default ON): the 256 floor below was a
  // menu-size proxy, but wrap/mirror addressing is the world-texture
  // signature the gate already trusts (menu atlases clamp), so a
  // 128-side wrap/mirror world texture (fence/rock detail) was
  // excluded by size alone and samples LOD 0..0 at every distance.
  // Admit >=128 when wrap/mirror both axes; clamp binds keep the 256
  // floor (basemap BC3 keeps its 128). Escape
  // tw2-no-gen-mips-small.txt restores the 256 floor.
  static const bool no_small_gen = TW2_FlagFilePresent("tw2-no-gen-mips-small.txt");
  // Mandate 1231c checker/haze (default ON): >1024 diffuse/normal
  // (2048 terrain) was excluded by the size cap, and the per-frame
  // byte budget would have deferred it forever anyway (a 2048 RGBA
  // chain is ~21 MiB > the 8 MiB/frame budget, so the budget check
  // can never pass). Admit up to 2048 for the admitted host classes
  // and let one oversize generation spend a whole frame's budget
  // (budget_count == 0 below); the 96 MiB resident cap and its
  // idlest-retire path still bound memory. Escape
  // tw2-no-gen-mips-large.txt restores the 1024 cap.
  static const bool no_large_gen = TW2_FlagFilePresent("tw2-no-gen-mips-large.txt");
  // Mandate 1231d checker (default ON): two gate shapes still sample
  // LOD 0..0 forever. (a) Clamp-addressed admitted diffuse/normal at
  // 256: the >=512 clamp waiver (654) left 256 clamp BC1/BC2/BC3/BC5
  // excluded by address alone, but 654's own reasoning applies whole
  // at 256 -- sidecar level 0 is an exact texel copy, a magnified
  // menu/atlas bind is bit-identical, only true minification taps
  // the chain. Waive clamp at >=256 for the admitted host classes.
  // Escape tw2-no-gen-mips-clamp256.txt restores the >=512 waiver.
  // (b) Elongated strips (512x32 fence/wood): smallest < 64 rejected
  // them by shape alone. Admit smallest >= 32 when largest >= 256;
  // the level cap below stops the chain while the short side is
  // still >= 4px. Escape tw2-no-gen-mips-strip.txt restores 64.
  static const bool no_clamp256_gen = TW2_FlagFilePresent("tw2-no-gen-mips-clamp256.txt");
  static const bool no_strip_gen = TW2_FlagFilePresent("tw2-no-gen-mips-strip.txt");
  // Mandate 1231e checker/haze (default ON): the capped classes
  // (wide/normal/BC2/override) stopped at 5 levels -- a 512 chain
  // ends at 32px, so a >16:1 grazing footprint (far ground, the
  // haze/checker field) still minifies the deepest level 2-8x and
  // aliases there. One more level (ends 16px on 512, 32px on 1024)
  // bounds that; alpha erosion grows by that one level only, the
  // same trade 652-654/1231c already accepted for levels 1-4.
  // Escape tw2-no-gen-mips-deep.txt restores the 5-level cap.
  static const bool no_deep_gen = TW2_FlagFilePresent("tw2-no-gen-mips-deep.txt");
  // Naming build opt-in diagnostic (default OFF): tw2-gen-mips-override.txt admits chained
  // diffuse (guest mip_levels > 1, today rejected at the generation gate) to a generated
  // sidecar chain, pricing the guest packed mip-tail. Own class boolean; the 652/653/654
  // escapes above keep restoring their behaviour exactly. Alpha-mask binds stay excluded,
  // caps/budget/safety gates below unchanged. Removing the flag = baseline.
  static const bool gen_mips_override = TW2_FlagFilePresent("tw2-gen-mips-override.txt");
  // work739 checker (default ON, escape tw2-no-gen-mips-bc3-chain.txt):
  // the 694 log's bc3-class rejects (x79 distinct) are NOT single-level
  // BC3 -- every one is guest fmt20 with a full guest chain (levels
  // 8-12), linear filters, device mips 0..0, and mip-lod-open already
  // opens maxLOD to that guest chain (495k chain binds opened). So the
  // remaining BC3 checker population samples a guest packed mip tail
  // whose content has never been priced: if the tail is stale, wrongly
  // packed or alpha-eroded, distance aliases exactly as reported while
  // every sampler-side lever reads engaged. Admit chained BC3 diffuse
  // (>=256, linear min/mag/mip) to the same generated RGBA8 sidecar the
  // override diagnostic builds -- level 0 exact texel copy, linear-light
  // alpha-weighted box levels, 6-level class cap, existing per-frame
  // budget (4 chains/16 MiB) and 144 MiB resident cap; the 694 census
  // population costs ~46 MiB resident, generated once per content hash.
  // Alpha-mask binds stay excluded below; point/BaseMap binds keep the
  // guest chain whole. Escape restores the guest chain exactly;
  // tw2-no-gen-mips.txt still kills the whole sidecar.
  // work790 review: only the proven 694 population (device mips 0..0,
  // the range mip-lod-open already opens to the guest chain). A bind
  // declaring a nonzero range keeps its guest cap whole (the
  // checker753 rule): the sidecar sampler sets maxLOD to the class
  // cap (<=5) and clamps minLOD into it, so admitting a capped bind
  // would widen past its cap, truncate its range, or sample below
  // its floor. The opt-in override diagnostic is unchanged.
  static const bool no_bc3_chain_gen =
      TW2_FlagFilePresent("tw2-no-gen-mips-bc3-chain.txt");
  const bool bc3_chain = !no_bc3_chain_gen && t.mip_levels > 1 &&
                         std::max(t.width, t.height) >= 256 &&
                         t.host_format == plume::RenderFormat::BC3_UNORM &&
                         u32(t.guest_format) == 20u &&
                         device_fetch.MinMipLevel() == 0 &&
                         device_fetch.MaxMipLevel() == 0 &&
                         device_fetch.MipFilter() != TextureFilter::BaseMap &&
                         device_fetch.MipFilter() != TextureFilter::Point &&
                         device_fetch.MinFilter() != TextureFilter::Point &&
                         device_fetch.MagFilter() != TextureFilter::Point;
  // work999+1008 checker (default ON, escape
  // tw2-no-gen-mips-bc3-deep.txt): the bc3_chain sidecar above is
  // created at full depth for <=1024, but the 6-level class cap
  // below stops its sampler at maxLOD 5 -- narrower than the guest
  // chain the console samples (levels 8-12 in the 694 population,
  // packed tail included). Past lambda 5 (>32 texels/px minor-axis
  // minification) the deepest admitted level is itself minified
  // 2-8x and aliases: far-field sparkle/checker by construction.
  // Deepen bc3_chain only to console parity,
  // min(full levels, max(6, guest mip_levels)): never past the
  // guest declaration for the deep levels, and never shallower
  // than the old 6 cap for a short guest chain (mip_levels 2-5
  // keeps exactly today's depth); strip/NPOT/cap872 guards below
  // still apply (strip stops the short side at 4px, so a 256
  // chain deepens 6->7 levels, maxLOD 5->6, not to 1x1), and
  // every other capped class (wide/normal/BC2/BaseMap/semantic and
  // the opt-in override diagnostic on non-bc3_chain binds) keeps
  // the 6-level cap. The older tw2-no-gen-mips-deep.txt escape
  // also holds bc3_chain at its 5-level cap, so no escape is
  // silently overridden. Escape restores the 6-level cap exactly.
  static const bool no_bc3_deep_gen =
      TW2_FlagFilePresent("tw2-no-gen-mips-bc3-deep.txt");
  const bool bc3_deep = bc3_chain && !no_bc3_deep_gen && !no_deep_gen;
  // Create depth stays deterministic per texture (1231e): a
  // >1024 bc3-shaped texture first bound through a non-deep class
  // (e.g. the override diagnostic on a nonzero-range bind) must
  // not bake a 6-level sidecar a later bc3_chain bind then samples
  // truncated. Lift create_levels by texture shape, not bind
  // class; levels past 4 cost <1% bytes and budget/resident caps
  // below are unchanged. Flags latch per process, so the shape
  // predicate cannot change under a live sidecar.
  const bool bc3_deep_texture = !no_bc3_chain_gen && !no_bc3_deep_gen &&
                                !no_deep_gen && t.mip_levels > 1 &&
                                std::max(t.width, t.height) >= 256 &&
                                t.host_format == plume::RenderFormat::BC3_UNORM &&
                                u32(t.guest_format) == 20u;
  // work1017c checker (default ON, escape
  // tw2-no-gen-mips-bc3-strip.txt): the deep lift above still stops
  // at the strip guard (short side >= 4px), so a square bc3_chain
  // sidecar samples maxLOD 2 levels short of the guest chain the
  // console samples to 1x1 (256: class 7/maxLOD 6/deepest 4x4 vs
  // guest 9/8/1x1) and create_levels is strip-capped too, so the
  // image does not even hold the 2x2/1x1 levels. Past lambda 6 the
  // 4px level is itself minified and aliases -- the same
  // construction work999 priced at lambda 5, one guard later.
  // Lift the strip guard for bc3_deep only, square-ish shapes
  // (aspect <= 2, so generation stays exact-halving under the NPOT
  // cap below and no elongated streak level is invented); guest
  // declaration, NPOT exact cap and cap872 still bound the depth.
  // Elongated binds keep the guard whole and are counted
  // (strip-excluded) so a log prices widening later. Escape
  // restores the strip guard exactly, deep lift untouched.
  static const bool no_bc3_strip_gen =
      TW2_FlagFilePresent("tw2-no-gen-mips-bc3-strip.txt");
  // work1045b checker (OPT-IN, default OFF, tw2-gen-mips-bc1-chain.txt):
  // the build700 log names chained BC1 guest packed tail as the top
  // checker candidate (275,979/400,000 binds, 93.69% of guest-chain,
  // levels 9+ 196,359; contributor 15-25%, not proven). The existing
  // tw2-gen-mips-override.txt already admits chained BC1, but confounded
  // (BC2/BC5/nonzero-range/BaseMap BC3 ride along) and capped at 6
  // class levels against a 9+ guest chain, so neither outcome prices
  // BC1. This is the dedicated, clean A/B: guest fmt18/BC1 >=256,
  // device mips 0..0 only (checker753 rule, as bc3_chain), linear
  // min/mag, mip linear or BaseMap (BaseMap-linear chained binds are
  // already LOD-opened to the guest chain by build 648 and single-level
  // BaseMap BC1 already gets a sidecar by build 653, so excluding
  // BaseMap would miss the terrain-splat shape for no safety gain;
  // point binds keep the guest chain whole). Depth is console parity
  // like bc3_deep (below), never the 6-level override cap. Default OFF
  // because the resident cost is unpriced (distinct BC1 count unknown;
  // BC3 sidecars already hold 61 MiB of the 144 MiB cap, so a large
  // BC1 distinct set could evict them and churn generation against
  // movement) and BC1 1-bit-alpha cutout erosion under the
  // alpha-weighted box is untested on device. The census below runs
  // on the shape whether or not the opt-in is present, so a baseline
  // log prices distinct count + sidecar bytes before any default-on
  // decision. Removing the flag + restart restores the guest chain
  // exactly; tw2-no-gen-mips.txt still kills the whole sidecar.
  static const bool bc1_chain_optin =
      TW2_FlagFilePresent("tw2-gen-mips-bc1-chain.txt");
  const bool bc1_shape = t.mip_levels > 1 &&
                         std::max(t.width, t.height) >= 256 &&
                         t.host_format == plume::RenderFormat::BC1_UNORM &&
                         u32(t.guest_format) == 18u &&
                         device_fetch.MinMipLevel() == 0 &&
                         device_fetch.MaxMipLevel() == 0 &&
                         device_fetch.MipFilter() != TextureFilter::Point &&
                         device_fetch.MinFilter() != TextureFilter::Point &&
                         device_fetch.MagFilter() != TextureFilter::Point;
  const bool bc1_chain = bc1_chain_optin && bc1_shape;
  const bool bc1_deep = bc1_chain && !no_deep_gen;
  // Create depth deterministic per texture (1231e), as bc3_deep_texture:
  // a >1024 BC1 texture first bound through the override diagnostic
  // must not bake a 6-level sidecar a later bc1_chain bind samples
  // truncated. Shape-gated on the opt-in, so baseline create depth is
  // byte-identical behaviour.
  const bool bc1_deep_texture = bc1_chain_optin && !no_deep_gen &&
                                t.mip_levels > 1 &&
                                std::max(t.width, t.height) >= 256 &&
                                t.host_format == plume::RenderFormat::BC1_UNORM &&
                                u32(t.guest_format) == 18u;
  // work1045b BC1 census (log-only, runs on bc1_shape with or without
  // the opt-in): prices the admission before any default-on decision --
  // bind weight, BaseMap share (the shape bc3_chain excludes), packed
  // share, distinct VAs (cap 256, cap-full binds counted, no map find
  // once full), estimated RGBA8 sidecar bytes at parity depth for the
  // distinct set (against the 144 MiB resident cap BC3 already holds
  // 61 MiB of), and, in an opt-in run, deep/sidecar-ready/hash-match
  // engagement. Placed before the early return below so BaseMap binds
  // are counted in a baseline run too (they return there when the
  // opt-in is off); alpha-mask/not-uploaded bc1_shape binds are counted
  // here, unlike the bc3 census (checker1013 bounds alpha at 0.84%).
  // Plain counters: render-thread only, as the bc3 census above.
  static const bool bc1_no_npot =
      TW2_FlagFilePresent("tw2-no-gen-mips-npot.txt");
  if (bc1_shape) {
    static uint64_t bc1_binds = 0, bc1_basemap = 0, bc1_packed = 0,
        bc1_deep_binds = 0, bc1_ready = 0, bc1_hash = 0, bc1_cap_full = 0,
        bc1_distinct_bytes = 0;
    static std::unordered_map<u32, uint32_t> bc1_seen;
    const uint64_t bc1_n = ++bc1_binds;
    if (device_fetch.MipFilter() == TextureFilter::BaseMap)
      ++bc1_basemap;
    if (device_fetch.PackedMips())
      ++bc1_packed;
    // Parity/capped math only where it is read (deep counter, new
    // distinct bytes, log line): baseline binds pay counters only.
    const bool bc1_log = bc1_n == 1 || bc1_n == 1000 || bc1_n == 10000 ||
                         bc1_n % 100000 == 0;
    bool bc1_new = false;
    if (bc1_seen.size() >= 256) {
      ++bc1_cap_full;
    } else if (bc1_seen.emplace(t.guest_va, 1).second) {
      bc1_new = true;
    }
    uint32_t bc1_parity = 0, bc1_capped = 0;
    if (bc1_deep || bc1_new || bc1_log) {
    const uint32_t bc1_largest = std::max(t.width, t.height);
    const uint32_t bc1_smallest = std::min(t.width, t.height);
    const uint32_t bc1_full =
        32 - uint32_t(std::countl_zero(std::max(bc1_largest, 1u)));
    auto bc1_strip_cap = [bc1_smallest](uint32_t levels) {
      while (levels > 1 && (bc1_smallest >> (levels - 1)) < 4)
        --levels;
      return levels;
    };
    const uint32_t bc1_exact =
        std::min(uint32_t(std::countr_zero(std::max(t.width, 1u))),
                 uint32_t(std::countr_zero(std::max(t.height, 1u)))) +
        1u;
    const bool bc1_square = bc1_largest <= 2u * bc1_smallest;
    bc1_parity = std::min(bc1_full, std::max(6u, t.mip_levels));
    if (!bc1_square)
      bc1_parity = bc1_strip_cap(bc1_parity);
    if (!bc1_no_npot)
      bc1_parity = std::min(bc1_parity, bc1_exact);
    bc1_capped = std::min(bc1_full, no_deep_gen ? 5u : 6u);
    if (bc1_largest > 1024)
      bc1_capped = std::min(bc1_capped, 6u);
    bc1_capped = bc1_strip_cap(bc1_capped);
    if (!bc1_no_npot)
      bc1_capped = std::min(bc1_capped, bc1_exact);
    if (bc1_deep && bc1_parity > bc1_capped)
      ++bc1_deep_binds;
    }
    if (t.gen_mips && t.gen_mips_levels > 1) {
      ++bc1_ready;
      if (t.content_hash != 0 && t.gen_mips_hash == t.content_hash)
        ++bc1_hash;
    }
    if (bc1_new) {
      for (uint32_t level = 0; level < bc1_parity; ++level)
        bc1_distinct_bytes += uint64_t(std::max(1u, t.width >> level)) *
                              std::max(1u, t.height >> level) * 4u;
    }
    if (bc1_log) {
      char line[512];
      std::snprintf(line, sizeof(line),
                    "[gen-mips-bc1-chain] binds %llu basemap %llu packed %llu "
                    "deep-binds %llu sidecar-ready %llu hash-match %llu "
                    "distinct %zu cap-full-binds %llu distinct-sidecar-MiB %llu "
                    "optin %s (last %08X %ux%u guest levels %u parity-levels %u "
                    "capped-levels %u; opt-in tw2-gen-mips-bc1-chain.txt)",
                    (unsigned long long)bc1_n,
                    (unsigned long long)bc1_basemap,
                    (unsigned long long)bc1_packed,
                    (unsigned long long)bc1_deep_binds,
                    (unsigned long long)bc1_ready,
                    (unsigned long long)bc1_hash, bc1_seen.size(),
                    (unsigned long long)bc1_cap_full,
                    (unsigned long long)(bc1_distinct_bytes >> 20),
                    bc1_chain_optin ? "ON" : "OFF", t.guest_va, t.width,
                    t.height, t.mip_levels, bc1_parity, bc1_capped);
      TW2_PortLog(line);
    }
  }
  const bool override_diffuse =
      (gen_mips_override || bc3_chain || bc1_chain) && t.mip_levels > 1 &&
      std::max(t.width, t.height) >= 256 &&
      (t.host_format == plume::RenderFormat::BC1_UNORM ||
       t.host_format == plume::RenderFormat::BC3_UNORM ||
       // Mandate 1231d: price the alpha-net (BC2) and normal (BC5)
       // packed tails too, not only diffuse -- an override run that
       // cannot admit them cannot exonerate their tail.
       t.host_format == plume::RenderFormat::BC2_UNORM ||
       t.host_format == plume::RenderFormat::BC5_UNORM) &&
      device_fetch.MipFilter() != TextureFilter::Point &&
      device_fetch.MinFilter() != TextureFilter::Point &&
      device_fetch.MagFilter() != TextureFilter::Point;
  if (override_diffuse) {
    static std::atomic<unsigned> override_said{0};
    if (override_said.fetch_add(1, std::memory_order_relaxed) == 0)
      // work790: name the escape that actually restores this bind's
      // class; bc3_chain is default-on, so the opt-in removal text
      // alone sent the A/B to a flag that may not exist.
      TW2_PortLog(bc1_chain && !gen_mips_override
                      ? "[gen-mips-bc1-chain] engaged (opt-in "
                        "tw2-gen-mips-bc1-chain.txt; remove it + restart "
                        "to restore the guest chain)"
                      : bc3_chain && !gen_mips_override
                      ? "[gen-mips-bc3-chain] engaged (default ON, escape "
                        "tw2-no-gen-mips-bc3-chain.txt restores the guest chain)"
                      : "[gen-mips-override] engaged (opt-in diagnostic, remove "
                        "tw2-gen-mips-override.txt to restore)");
  }
  if (no_gen_mips || alpha_mask || !t.texture || !t.uploaded || t.empty_upload ||
      (device_fetch.MipFilter() == TextureFilter::BaseMap && !basemap_diffuse &&
       !normal_bc5 && !bc2_diffuse && !basemap_single && !semantic_only &&
       !override_diffuse) ||
      (t.host_format == plume::RenderFormat::BC3_UNORM && !basemap_bc3 && !bc3_linear &&
       !override_diffuse)) {
    // Round691: name the silent rejects. Until now only wide-diffuse
    // gate rejects printed; alpha-mask / not-uploaded / empty-upload
    // (streaming not landed) / BaseMap-of-unadmitted-format (incl.
    // signed BC4/BC5 SNORM) / BC3-of-unadmitted-class returned with
    // no line, so a log could not price the remaining single-level
    // checker population. Log-only, deduped per VA+reason, summary
    // every 100k; behaviour unchanged.
    if (!no_gen_mips && std::max(t.width, t.height) >= 128) {
      // work1012d: reason index, not reason[0] -- "no-texture" and
      // "not-uploaded" share 'n', "basemap-format" and "bc3-class"
      // share 'b', so the old dedup key silently swallowed the
      // second reason for the same VA+format and the 698 "46
      // distinct" undercounts reject populations. Per-reason
      // totals ride the summary line so one log prices which
      // population carries the remaining checker. Log-only.
      const unsigned reason_idx = alpha_mask        ? 0u
                                  : !t.texture      ? 1u
                                  : !t.uploaded     ? 2u
                                  : t.empty_upload  ? 3u
                                  : device_fetch.MipFilter() ==
                                            TextureFilter::BaseMap
                                        ? 4u
                                        : 5u;
      const char *reason = reason_idx == 0   ? "alpha-mask"
                           : reason_idx == 1 ? "no-texture"
                           : reason_idx == 2 ? "not-uploaded"
                           : reason_idx == 3 ? "empty-upload"
                           : reason_idx == 4 ? "basemap-format"
                                             : "bc3-class";
      static unsigned long long early_rejects = 0;
      static unsigned long long early_reject_by_reason[6] = {};
      ++early_reject_by_reason[reason_idx];
      const unsigned long long reject_n = ++early_rejects;
      static std::unordered_map<uint64_t, uint32_t> early_seen;
      // work1018d: distinct cap saturation was silent -- past 256
      // distinct keys the line still read "distinct 256" with no
      // sign the population had outgrown the table, and summaries
      // only rode reject_n % 100000, so a short run after the cap
      // filled priced nothing. Count binds while the cap is full
      // (binds, not distinct: no per-bind map find on the reject
      // path) and log-spaced summaries. Log-only.
      static unsigned long long early_cap_full = 0;
      if (early_seen.size() >= 256)
        ++early_cap_full;
      const uint64_t early_key =
          (uint64_t(t.guest_va) << 8) ^ uint64_t(reason_idx) ^
          (uint64_t(t.host_format) << 32);
      if ((early_seen.size() < 256 && early_seen.emplace(early_key, 1).second) ||
          reject_n == 1000 || reject_n == 10000 || reject_n % 100000 == 0) {
        char line[512];
        std::snprintf(
            line, sizeof(line),
            "[gen-mips-reject] %s %08X guest fmt %u host %u %ux%u levels %u "
            "addr %u/%u filt %u/%u/%u device mips %u..%u uploaded %d empty %d "
            "hash %016llX (#%llu distinct %zu cap-full-binds %llu; guest level kept) "
            "by-reason alpha %llu notex %llu noupload %llu empty %llu "
            "basemap %llu bc3class %llu",
            reason, t.guest_va, u32(t.guest_format), u32(t.host_format), t.width,
            t.height, t.mip_levels, u32(device_fetch.Address(0)),
            u32(device_fetch.Address(1)), u32(device_fetch.MagFilter()),
            u32(device_fetch.MinFilter()), u32(device_fetch.MipFilter()),
            device_fetch.MinMipLevel(), device_fetch.MaxMipLevel(), int(t.uploaded),
            int(t.empty_upload), (unsigned long long)t.content_hash, reject_n,
            early_seen.size(),
            (unsigned long long)early_cap_full,
            (unsigned long long)early_reject_by_reason[0],
            (unsigned long long)early_reject_by_reason[1],
            (unsigned long long)early_reject_by_reason[2],
            (unsigned long long)early_reject_by_reason[3],
            (unsigned long long)early_reject_by_reason[4],
            (unsigned long long)early_reject_by_reason[5]);
        TW2_PortLog(line);
      }
    }
    return UINT32_MAX;
  }
  {
    static std::atomic<unsigned> gen_mips_said{0};
    if (gen_mips_said.fetch_add(1, std::memory_order_relaxed) == 0)
      TW2_PortLog("[gen-mips] default ON, hardened BC1/BC4/R8 + single-level BaseMap BC3/BC1 diffuse "
                  "(escape tw2-no-gen-mips.txt)");
  }
  // Mandate 1231e (gen-mips depth identity): chain depth used to be
  // a per-bind class property baked into the sidecar at creation --
  // a texture first bound BaseMap/wide created a 5-level sidecar and
  // later plain linear binds of the same VA silently reused that
  // truncated chain (far LOD clamped, checker at distance), while
  // the reverse order let a capped bind sample past its erosion cap
  // and, on regeneration with a deeper class, indexed mip_targets
  // past the created count. Depth is now deterministic per texture:
  // the sidecar is always created at the plain-class depth
  // (create_levels), and each bind's sampler opens only to its own
  // class cap (class_levels) via levels_out. Extra levels cost
  // <1% bytes past level 4. No escape: the old shape was a bug, and
  // tw2-no-gen-mips-deep.txt still restores the 5-level class cap.
  const uint32_t gen_largest = std::max(t.width, t.height);
  const uint32_t gen_smallest = std::min(t.width, t.height);
  const uint32_t gen_full_levels = 32 - uint32_t(std::countl_zero(std::max(gen_largest, 1u)));
  auto gen_strip_cap = [gen_smallest](uint32_t levels) {
    while (levels > 1 && (gen_smallest >> (levels - 1)) < 4)
      --levels;
    return levels;
  };
  uint32_t class_levels = gen_full_levels;
  if (bc3_deep || bc1_deep)
    // work999: console parity for bc3_chain only (see above);
    // max() keeps a short guest chain at today's 6, never below.
    // work1045b: bc1_chain (opt-in) gets the same parity -- a 6-level
    // cap against the 9+ guest chain would truncate far LOD and could
    // worsen the checker it is pricing.
    class_levels = std::min(class_levels, std::max(6u, t.mip_levels));
  else if (override_diffuse || wide_diffuse || normal_bc5 || bc2_diffuse ||
           basemap_single || semantic_only)
    class_levels = std::min(class_levels, no_deep_gen ? 5u : 6u);
  if (gen_largest > 1024 && !bc3_deep && !bc1_deep)
    class_levels = std::min(class_levels, 6u);
  // work1017c: strip lift (see above); shape is per-texture, so
  // create depth stays deterministic (1231e) whichever bind class
  // generates first. Extra levels past 4px cost <= 84 B/sidecar.
  const bool bc3_strip_shape = gen_largest <= 2u * gen_smallest;
  if (!((bc3_deep && bc3_strip_shape && !no_bc3_strip_gen) ||
        (bc1_deep && bc3_strip_shape)))
    class_levels = gen_strip_cap(class_levels);
  uint32_t create_levels = gen_full_levels;
  if (gen_largest > 1024 && !bc3_deep_texture && !bc1_deep_texture)
    create_levels = std::min(create_levels, 6u);
  if (!((bc3_deep_texture && bc3_strip_shape && !no_bc3_strip_gen) ||
        (bc1_deep_texture && bc3_strip_shape)))
    create_levels = gen_strip_cap(create_levels);
  // Mandate 1231g (checker/haze, default ON, escape
  // tw2-no-gen-mips-npot.txt): non-power-of-two world textures
  // (768x512, 720x480-class) were excluded by the has_single_bit
  // gate below and sample LOD 0..0 forever, although every level
  // that halves both dimensions exactly is generated by the same
  // 2x2 box with no edge texel dropped or stretched. Cap the
  // chain at the exact-halving depth (min trailing zeros + 1);
  // the gate below admits NPOT only when that depth is >= 3
  // (both sides divisible by 4), so odd-dimension textures keep
  // the guest level whole.
  static const bool no_npot_gen = TW2_FlagFilePresent("tw2-no-gen-mips-npot.txt");
  const uint32_t exact_levels =
      std::min(uint32_t(std::countr_zero(std::max(t.width, 1u))),
               uint32_t(std::countr_zero(std::max(t.height, 1u)))) +
      1u;
  if (!no_npot_gen) {
    class_levels = std::min(class_levels, exact_levels);
    create_levels = std::min(create_levels, exact_levels);
  }
  // work999+1008 census (log-only, bounded): price how often the
  // old 6-level cap would have bound on bc3_chain binds at all, in
  // deep and escape runs alike, so a device log can separate
  // "cap never binds here" from "deep levels sampled and the
  // squares stayed". Counts binds reaching depth computation
  // (alpha-mask already returned, point excluded by bc3_chain
  // itself; cap872 below is identity on bc3_chain's device 0..0
  // range, so class_levels here is the sampled depth). work1008
  // adds: which guard still truncates after the deep lift (strip
  // short-side>=4 / NPOT exact-halving / guest declaration),
  // packed-mips share, sidecar hash match, and a per-distinct-VA
  // [checker1008] line (<=256) carrying the guest mip layout
  // (page/offset/pitch/tail offsets/slice bytes at the capped,
  // deep and guest-deepest levels, from the header fetch in
  // t.desc -- not device_fetch, whose mip range arrives 0..0),
  // host sidecar view baseMip/levelCount, effective sampler
  // min/maxLOD, and content/gen-mips hashes with the base/mip
  // extent sizes SampleHash probes. Layout calls run only on a
  // new distinct VA, never per bind.
  if (bc3_chain) {
    const uint32_t guest_target =
        std::min(gen_full_levels, std::max(6u, t.mip_levels));
    uint32_t capped_levels = std::min(gen_full_levels, no_deep_gen ? 5u : 6u);
    if (gen_largest > 1024)
      capped_levels = std::min(capped_levels, 6u);
    capped_levels = gen_strip_cap(capped_levels);
    const uint32_t strip_target = gen_strip_cap(guest_target);
    uint32_t deep_target = strip_target;
    if (!no_npot_gen) {
      capped_levels = std::min(capped_levels, exact_levels);
      deep_target = std::min(deep_target, exact_levels);
    }
    // work1040b: plain counters (GenMipsSlotLocked is called only
    // from BindTextureLocked, render-thread only; the seen maps
    // beside these censuses already assume it).
    static uint64_t bc3_binds = 0, cap_would_bind = 0, deep_binds = 0,
        strip_still = 0, strip_lift = 0, strip_excluded = 0, npot_still = 0,
        packed_binds = 0, hash_match = 0, sidecar_ready = 0;
    const uint64_t bind_n = ++bc3_binds;
    if (capped_levels < deep_target)
      ++cap_would_bind;
    if (bc3_deep && class_levels > capped_levels)
      ++deep_binds;
    if (strip_target < guest_target)
      ++strip_still;
    // work1017c: strip-lift binds actually sample past the old
    // strip guard; strip-excluded are deep binds the aspect gate
    // kept on it (the population a wider lift would move).
    if (bc3_deep && class_levels > strip_target)
      ++strip_lift;
    if (bc3_deep && !bc3_strip_shape && strip_target < guest_target)
      ++strip_excluded;
    if (!no_npot_gen && deep_target < strip_target)
      ++npot_still;
    if (device_fetch.PackedMips())
      ++packed_binds;
    if (t.gen_mips && t.gen_mips_levels > 1) {
      ++sidecar_ready;
      if (t.content_hash != 0 && t.gen_mips_hash == t.content_hash)
        ++hash_match;
    }
    static std::unordered_map<u32, uint32_t> checker1008_seen;
    // work1018d: same silent-saturation gap as early-reject above:
    // past 256 distinct BC3 VAs no [checker1008] line names the new
    // textures and nothing said the table was full. Count binds
    // while full; ride the summary below. Log-only.
    static uint64_t checker1008_cap_full = 0;
    if (checker1008_seen.size() >= 256)
      ++checker1008_cap_full;
    const bool checker1008_new =
        checker1008_seen.size() < 256 && checker1008_seen.emplace(t.guest_va, 1).second;
    if (checker1008_new) {
      TextureFetch guest_fetch;
      std::memcpy(guest_fetch.dword, t.desc, sizeof(guest_fetch.dword));
      const uint32_t guest_deepest = t.mip_levels - 1;
      const uint32_t capped_deepest = capped_levels - 1;
      const uint32_t class_deepest = class_levels - 1;
      const TextureLevelLayout lay_cap = GetTextureLevelLayout(guest_fetch, capped_deepest);
      const TextureLevelLayout lay_class = GetTextureLevelLayout(guest_fetch, class_deepest);
      const TextureLevelLayout lay_guest = GetTextureLevelLayout(guest_fetch, guest_deepest);
      char line[896];
      std::snprintf(
          line, sizeof(line),
          "[checker1008] %08X fmt %u %ux%u guest-levels %u device %u..%u packed %d tiled %d "
          "base-page %05X mip-page %05X extent %u+%u hash %016llX gen-hash %016llX match %d "
          "host baseMip %u levelCount %u create %u class %u capped %u samplerLOD %u..%u bias %d aniso %u "
          "guestL%u %ux%u page %05X off %u pitch %u lay-h %u in-tail %d tail %u,%u,%u slice %u "
          "classL%u %ux%u page %05X off %u in-tail %d tail %u,%u slice %u "
          "capL%u %ux%u page %05X off %u in-tail %d tail %u,%u slice %u (#%llu distinct %zu)",
          t.guest_va, u32(t.guest_format), t.width, t.height, t.mip_levels,
          device_fetch.MinMipLevel(), device_fetch.MaxMipLevel(),
          int(device_fetch.PackedMips()), int(device_fetch.Tiled()),
          guest_fetch.BasePage(), guest_fetch.MipPage(), t.sample_sizes[0],
          t.sample_sizes[1], (unsigned long long)t.content_hash,
          (unsigned long long)t.gen_mips_hash,
          int(t.content_hash != 0 && t.gen_mips_hash == t.content_hash),
          t.gen_mips ? t.gen_mips->view_desc.mipSlice : 0u,
          t.gen_mips ? t.gen_mips->view_desc.mipLevels : 0u, create_levels, class_levels,
          capped_levels, device_fetch.MinMipLevel(), class_deepest,
          int(device_fetch.LodBias()), unsigned(device_fetch.Anisotropy()), guest_deepest,
          std::max(1u, t.width >> guest_deepest), std::max(1u, t.height >> guest_deepest),
          lay_guest.page, lay_guest.offset, lay_guest.pitch_texels, lay_guest.height,
          int(lay_guest.in_tail),
          lay_guest.tail_x_blocks, lay_guest.tail_y_blocks, lay_guest.tail_z,
          lay_guest.slice_bytes, class_deepest,
          std::max(1u, t.width >> class_deepest), std::max(1u, t.height >> class_deepest),
          lay_class.page, lay_class.offset, int(lay_class.in_tail), lay_class.tail_x_blocks,
          lay_class.tail_y_blocks,
          lay_class.slice_bytes, capped_deepest,
          std::max(1u, t.width >> capped_deepest), std::max(1u, t.height >> capped_deepest),
          lay_cap.page, lay_cap.offset, int(lay_cap.in_tail), lay_cap.tail_x_blocks,
          lay_cap.tail_y_blocks,
          lay_cap.slice_bytes, (unsigned long long)bind_n, checker1008_seen.size());
      TW2_PortLog(line);
    }
    // work1018d: log-spaced summaries (1/1k/10k/100k...) -- bind 1
    // alone cannot price strip-lift share, and a scene binding
    // under 100k bc3_chain draws never got a second line.
    if (bind_n == 1 || bind_n == 1000 || bind_n == 10000 ||
        bind_n % 100000 == 0) {
      char line[704];
      std::snprintf(line, sizeof(line),
                    "[gen-mips-bc3-deep] bc3 binds %llu cap-would-bind %llu deep-binds %llu "
                    "strip-still %llu strip-lift %llu strip-excluded %llu npot-still %llu "
                    "packed %llu sidecar-ready %llu hash-match %llu cap-full-binds %llu "
                    "deep %s (last %08X %ux%u guest levels %u class-levels %u capped-levels %u "
                    "create-levels %u; escape tw2-no-gen-mips-bc3-deep.txt)",
                    (unsigned long long)bind_n,
                    (unsigned long long)cap_would_bind,
                    (unsigned long long)deep_binds,
                    (unsigned long long)strip_still,
                    (unsigned long long)strip_lift,
                    (unsigned long long)strip_excluded,
                    (unsigned long long)npot_still,
                    (unsigned long long)packed_binds,
                    (unsigned long long)sidecar_ready,
                    (unsigned long long)hash_match,
                    (unsigned long long)checker1008_cap_full,
                    bc3_deep ? "ON" : "OFF", t.guest_va, t.width, t.height, t.mip_levels,
                    class_levels, capped_levels, create_levels);
      TW2_PortLog(line);
    }
  }
  // work872 sampler/haze (default ON, escape
  // tw2-no-gen-mips-cap-guard.txt): the sidecar sampler opens
  // maxLOD to class_levels-1 whatever range the device fetch
  // declares (SamplerSlotUncached gen_levels branch), and clamps
  // minLOD down into the chain. That opening is the fix for the
  // proven 0..0 population, but a bind declaring a nonzero range
  // is a guest LOD cap/floor the LOD-open path and the bc3_chain
  // gate already respect (checker753 rule): widening past its cap
  // samples coarser than the guest asked (blur), and lowering its
  // floor samples sharper (checker). The checker753 census never
  // counted this class -- it sits in the else-if after a sidecar
  // hit -- so count capped sidecar binds here and keep their
  // declared range whole: class_levels stops at the cap (BaseMap:
  // the floor level only), a cap of one level or a floor below
  // the chain keeps the guest bind whole. Identity on 0..0 binds,
  // which are ~every world bind in the 694 log; create_levels is
  // untouched, so other binds of the same texture still generate
  // and sample the full chain. The sampler memo keys gen_levels,
  // so a capped and an uncapped bind cannot share a sampler.
  {
    static const bool no_cap_guard =
        TW2_FlagFilePresent("tw2-no-gen-mips-cap-guard.txt");
    const uint32_t dev_min = device_fetch.MinMipLevel();
    const uint32_t dev_max = device_fetch.MaxMipLevel();
    if (dev_min != 0 || dev_max != 0) {
      const uint32_t cap_levels =
          (device_fetch.MipFilter() == TextureFilter::BaseMap ? dev_min : dev_max) + 1;
      const bool floor_below_chain = dev_min >= class_levels;
      const bool cap_truncates = !floor_below_chain && cap_levels < class_levels;
      static uint64_t capped_binds = 0, floor_below = 0, truncated = 0;
      const uint64_t capped_n = ++capped_binds;
      if (floor_below_chain)
        ++floor_below;
      if (cap_truncates)
        ++truncated;
      if (capped_n == 1 || capped_n % 100000 == 0) {
        char line[288];
        std::snprintf(line, sizeof(line),
                      "[gen-mips-cap872] capped gen-mips binds %llu floor-below-chain %llu "
                      "cap-truncated %llu guard %s (last %08X fmt %u %ux%u device mips %u..%u "
                      "class-levels %u; escape tw2-no-gen-mips-cap-guard.txt)",
                      (unsigned long long)capped_n,
                      (unsigned long long)floor_below,
                      (unsigned long long)truncated,
                      no_cap_guard ? "OFF" : "ON", t.guest_va, u32(t.guest_format), t.width,
                      t.height, dev_min, dev_max, class_levels);
        TW2_PortLog(line);
      }
      if (!no_cap_guard) {
        if (floor_below_chain || cap_levels <= 1 ||
            (device_fetch.MipFilter() != TextureFilter::BaseMap && dev_min > dev_max))
          return UINT32_MAX;
        class_levels = std::min(class_levels, cap_levels);
      }
    }
  }
  // Mandate 1231g (checker, default ON, escape
  // tw2-no-gen-mips-point-guard.txt): the generation gate below
  // rejects point-filtered binds, but the ready-chain path under it
  // did not -- a texture first bound linear (chain generated) and
  // later bound point (splat index / data fetch of the same VA)
  // silently sampled the sidecar with maxLOD opened, mipmap mode
  // forced linear and the aniso floor applied: point semantics
  // broken by bind order. Point binds keep the guest level whole,
  // exactly as the LOD-open path already treats them.
  static const bool no_point_guard =
      TW2_FlagFilePresent("tw2-no-gen-mips-point-guard.txt");
  if (!no_point_guard &&
      (device_fetch.MinFilter() == TextureFilter::Point ||
       device_fetch.MagFilter() == TextureFilter::Point ||
       device_fetch.MipFilter() == TextureFilter::Point))
    return UINT32_MAX;
  // Ready chain for exactly this content: sample it.
  if (t.gen_mips && t.gen_mips_levels > 1 && t.content_hash != 0 &&
      t.gen_mips_hash == t.content_hash) {
    if (override_diffuse) {
      static uint64_t override_sampled = 0;
      const uint64_t sampled_n = ++override_sampled;
      static std::unordered_map<u32, uint32_t> override_hit_seen;
      if (override_hit_seen.size() < 256 &&
          override_hit_seen.emplace(t.guest_va, 1).second) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[gen-mips-override] %08X guest fmt %u %ux%u guest levels %u sidecar "
                      "levels %u class-levels %u filt %u/%u/%u sampled %llu",
                      t.guest_va, u32(t.guest_format), t.width, t.height, t.mip_levels,
                      t.gen_mips_levels, class_levels, u32(device_fetch.MagFilter()),
                      u32(device_fetch.MinFilter()), u32(device_fetch.MipFilter()),
                      (unsigned long long)sampled_n);
        TW2_PortLog(line);
      }
    }
    if (wide_diffuse) {
      static std::unordered_map<u32, uint32_t> basemap_hit_seen;
      if (basemap_hit_seen.size() < 256 &&
          basemap_hit_seen.emplace(t.guest_va, 1).second) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[gen-mips-%s] sampled %08X guest fmt %u %ux%u levels %u "
                      "addr %u/%u filt %u/%u/%u (escape tw2-no-gen-mips-basemap.txt)",
                      basemap_diffuse ? "basemap" : "wide",
                      t.guest_va, u32(t.guest_format), t.width, t.height, t.gen_mips_levels,
                      u32(device_fetch.Address(0)), u32(device_fetch.Address(1)),
                      u32(device_fetch.MagFilter()), u32(device_fetch.MinFilter()),
                      u32(device_fetch.MipFilter()));
        TW2_PortLog(line);
      }
    }
    if (semantic_only) {
      static std::unordered_map<u32, uint32_t> semantic_hit_seen;
      if (semantic_hit_seen.size() < 64 &&
          semantic_hit_seen.emplace(t.guest_va, 1).second) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[gen-mips-semantic] sampled %08X guest fmt %u host %u %ux%u "
                      "levels %u addr %u/%u filt %u/%u/%u (escape "
                      "tw2-no-gen-mips-semantic.txt)",
                      t.guest_va, u32(t.guest_format), u32(t.host_format), t.width,
                      t.height, t.gen_mips_levels, u32(device_fetch.Address(0)),
                      u32(device_fetch.Address(1)), u32(device_fetch.MagFilter()),
                      u32(device_fetch.MinFilter()), u32(device_fetch.MipFilter()));
        TW2_PortLog(line);
      }
    }
    const uint32_t slot = SlotForSwizzle(*t.gen_mips, eff_swizzle);
    if (slot == UINT32_MAX || slot == kInvalidDescriptor)
      return UINT32_MAX;
    if (fx)
      fx->transition[1] = t.gen_mips.get();
    levels_out = std::min(class_levels, t.gen_mips_levels);
    if (levels_out <= 1)
      return UINT32_MAX;
    return slot;
  }
  // Generation gate (see header comment). Anything outside it keeps
  // sampling the guest level, bit-identical to build 634.
  const plume::RenderFormat sidecar_format = GenMipsSidecarFormat(t.host_format);
  const uint32_t largest = std::max(t.width, t.height);
  const uint32_t smallest = std::min(t.width, t.height);
  const bool wrap_or_mirror =
      (device_fetch.Address(0) == TextureAddress::Wrap ||
       device_fetch.Address(0) == TextureAddress::Mirror) &&
      (device_fetch.Address(1) == TextureAddress::Wrap ||
       device_fetch.Address(1) == TextureAddress::Mirror);
  if (sidecar_format == plume::RenderFormat::UNKNOWN || t.dimension != TextureDimension::Tex2D ||
      t.stacked || (t.mip_levels != 1 && !override_diffuse) || t.depth != 1 || t.dynamic ||
      t.changes != 0 ||
      t.lock_driven || t.content_hash == 0 ||
      largest < ((basemap_bc3 || (wrap_or_mirror && !no_small_gen)) ? 128u : 256u) ||
      largest > (no_large_gen ? 1024u : 2048u) ||
      smallest < ((!no_strip_gen && largest >= 256) ? 32u : 64u) ||
      ((!std::has_single_bit(t.width) || !std::has_single_bit(t.height)) &&
       (no_npot_gen || exact_levels < 3)) ||
      (!wrap_or_mirror && !(basemap_diffuse && !no_basemap_gen) && !basemap_single &&
       !semantic_only && !override_diffuse &&
       !(!no_wide_gen && largest >= (no_clamp256_gen ? 512u : 256u) &&
         (t.host_format == plume::RenderFormat::BC1_UNORM ||
          t.host_format == plume::RenderFormat::BC3_UNORM ||
          t.host_format == plume::RenderFormat::BC2_UNORM ||
          t.host_format == plume::RenderFormat::BC5_UNORM ||
          // Mandate 1231e: BC4/R8 single-channel (spec/height/detail)
          // clamp binds were the last admitted format the clamp
          // waiver skipped; 654's level-0-identity reasoning applies
          // whole. Same escape tw2-no-gen-mips-clamp256.txt.
          t.host_format == plume::RenderFormat::BC4_UNORM ||
          t.host_format == plume::RenderFormat::R8_UNORM))) ||
      device_fetch.MinFilter() == TextureFilter::Point ||
      device_fetch.MagFilter() == TextureFilter::Point ||
      device_fetch.MipFilter() == TextureFilter::Point || !State().texture_mip_ps) {
    if (override_diffuse) {
      static std::atomic<uint64_t> override_rejected{0};
      const uint64_t rejected_n =
          override_rejected.fetch_add(1, std::memory_order_relaxed) + 1;
      if (rejected_n <= 8 || rejected_n % 10000 == 0) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[gen-mips-override-summary] rejected %llu "
                      "(last %08X %ux%u guest levels %u)",
                      (unsigned long long)rejected_n, t.guest_va, t.width, t.height,
                      t.mip_levels);
        TW2_PortLog(line);
      }
    }
    if (wide_diffuse || basemap_single || semantic_only) {
      // Per-VA rejection naming, deduped by VA (build 653: the old
      // global 64-line cap could be burned by menu binds repeating
      // before gameplay ground binds ever printed).
      static std::unordered_map<u32, uint32_t> basemap_reject_seen;
      static std::atomic<unsigned long long> basemap_rejects{0};
      const unsigned long long reject_n =
          basemap_rejects.fetch_add(1, std::memory_order_relaxed) + 1;
      if ((basemap_reject_seen.size() < 256 &&
           basemap_reject_seen.emplace(t.guest_va, 1).second) ||
          reject_n % 100000 == 0) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[gen-mips-%s] REJECTED %08X fmt %u %ux%u stacked %d dynamic %d changes %u "
                      "lock %d hash %016llX addr %u/%u filt %u/%u/%u (guest level kept)",
                      semantic_only ? "semantic"
                      : basemap_single ? "basemap-single"
                      : basemap_diffuse ? "basemap" : "wide",
                      t.guest_va, u32(t.guest_format), t.width, t.height, int(t.stacked), int(t.dynamic), unsigned(t.changes),
                      int(t.lock_driven), (unsigned long long)t.content_hash,
                      u32(device_fetch.Address(0)), u32(device_fetch.Address(1)),
                      u32(device_fetch.MagFilter()), u32(device_fetch.MinFilter()),
                      u32(device_fetch.MipFilter()));
        TW2_PortLog(line);
      }
    }
    return UINT32_MAX;
  }
  // Mandate 1231e: class/create depth computed above (deterministic
  // per texture, per-bind class cap); generation always builds the
  // full create_levels chain so no later bind class truncates or
  // overruns it.
  const uint32_t levels = create_levels;
  const uint32_t bpp = sidecar_format == plume::RenderFormat::R8G8B8A8_UNORM ? 4
                       : sidecar_format == plume::RenderFormat::R8G8_UNORM   ? 2
                                                                             : 1;
  uint64_t bytes = 0;
  for (uint32_t level = 0; level < levels; ++level)
    bytes += uint64_t(std::max(1u, t.width >> level)) * std::max(1u, t.height >> level) * bpp;
  // Per-frame budget: defer, do not hitch.
  static uint64_t budget_frame = 0;
  static uint32_t budget_count = 0;
  static uint64_t budget_bytes = 0;
  if (budget_frame != g_frame) {
    budget_frame = g_frame;
    budget_count = 0;
    budget_bytes = 0;
  }
  // Mandate 1231c: one oversize (>budget) chain may spend a whole
  // frame's budget when nothing else generated this frame; without
  // this a 2048 chain defers forever and the large admission is dead.
  const uint32_t per_frame = GenMipsFast() ? 4u : kGenMipsPerFrame;
  const uint64_t bytes_per_frame =
      GenMipsFast() ? (16ull << 20) : kGenMipsBytesPerFrame;
  if (budget_count >= per_frame ||
      (budget_bytes + bytes > bytes_per_frame && budget_count != 0)) {
    static std::atomic<uint64_t> deferred{0};
    const uint64_t n = deferred.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4 || n % 600 == 0) {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "[gen-mips-budget] deferred %llu binds so far (budget "
                    "%u chains/%llu MiB per frame, resident %llu MiB; "
                    "escape tw2-no-gen-mips-fast.txt)",
                    (unsigned long long)n, per_frame,
                    (unsigned long long)(bytes_per_frame >> 20),
                    (unsigned long long)(g_gen_mips_bytes >> 20));
      TW2_PortLog(line);
    }
    return UINT32_MAX;
  }
  // Resident cap: retire idlest sidecars first; never fail the bind.
  const uint64_t replacing = t.gen_mips ? t.gen_mips_bytes : 0;
  const uint64_t cap_bytes = GenMipsFast() ? (144ull << 20) : kGenMipsCapBytes;
  const uint64_t idle_frames = GenMipsFast() ? 240u : 600u;
  while (g_gen_mips_bytes - replacing + bytes > cap_bytes) {
    HostTexture *idlest = nullptr;
    for (auto &[va, other] : g_textures) {
      if (!other || !other->gen_mips || other.get() == &t)
        continue;
      if (g_frame > other->used_frame + idle_frames &&
          (!idlest || other->used_frame < idlest->used_frame))
        idlest = other.get();
    }
    if (!idlest) {
      // work871 checker: a parked texture's sidecar counts in
      // g_gen_mips_bytes (ParkLocked moves owner and sidecar whole;
      // only RetireGenMipsLocked subtracts), but the search above
      // walks g_textures only, so parked chains -- up to the 96 MiB
      // park cap, with no time limit -- could hold the resident cap
      // shut and defer every new chain while nothing bound was idle
      // enough to retire. A parked texture is by definition not
      // bound; retiring the oldest parked entry that holds a
      // sidecar (the DropParkedLocked pressure shape) loses only a
      // possible restore, never a live bind. Defer only when neither
      // an idle bound sidecar nor a parked one exists.
      size_t parked_at = g_parked.size();
      for (size_t i = 0; i < g_parked.size(); ++i) {
        if (g_parked[i].t && g_parked[i].t->gen_mips) {
          parked_at = i;
          break;
        }
      }
      if (parked_at < g_parked.size()) {
        static std::atomic<unsigned> parked_said{0};
        if (parked_said.fetch_add(1, std::memory_order_relaxed) < 8) {
          char line[224];
          std::snprintf(line, sizeof(line),
                        "[gen-mips] cap held by parked sidecar: retiring parked %08X "
                        "(%llu MiB resident) so %08X %ux%u can generate",
                        g_parked[parked_at].va,
                        (unsigned long long)(g_gen_mips_bytes >> 20), t.guest_va, t.width,
                        t.height);
          TW2_PortLog(line);
        }
        UnparkAtLocked(parked_at, true);
        continue;
      }
      static std::atomic<unsigned> cap_said{0};
      const unsigned cap_n = cap_said.fetch_add(1, std::memory_order_relaxed);
      if (cap_n < 8 || cap_n % 600 == 0) {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "[gen-mips] cap reached (%llu MiB resident); %08X %ux%u keeps guest level",
                      (unsigned long long)(g_gen_mips_bytes >> 20), t.guest_va, t.width, t.height);
        TW2_PortLog(line);
      }
      return UINT32_MAX;
    }
    RetireGenMipsLocked(*idlest);
  }
  plume::RenderPipeline *pipeline = MipPipeline(sidecar_format);
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  const uint32_t source_slot = Level0Slot(t);
  if (!pipeline || !cmd || source_slot == kInvalidDescriptor)
    return UINT32_MAX;  // utility pipeline pending / no list: retry next bind
  if (t.gen_mips && (t.gen_mips->width != t.width || t.gen_mips->height != t.height ||
                     t.gen_mips->host_format != sidecar_format ||
                     t.gen_mips->mip_levels != levels))
    RetireGenMipsLocked(t);
  if (!t.gen_mips) {
    auto sidecar = std::make_unique<HostTexture>();
    plume::RenderTextureDesc desc =
        plume::RenderTextureDesc::Texture2D(t.width, t.height, levels, sidecar_format);
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
    sidecar->texture = State().device->createTexture(desc);
    if (!TextureCreated(sidecar->texture.get())) {
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "[gen-mips] sidecar creation FAILED %08X %ux%u fmt %u; guest level kept",
                      t.guest_va, t.width, t.height, u32(sidecar_format));
        TW2_PortLog(line);
      }
      return UINT32_MAX;
    }
    sidecar->texture->setName("tw2de gen-mips sidecar");
    sidecar->dimension = TextureDimension::Tex2D;
    sidecar->guest_va = t.guest_va;
    sidecar->width = sidecar->alloc_width = t.width;
    sidecar->height = sidecar->alloc_height = t.height;
    sidecar->depth = 1;
    sidecar->mip_levels = levels;
    sidecar->host_format = sidecar_format;
    sidecar->render_target = true;
    sidecar->view_desc = plume::RenderTextureViewDesc::Texture2D(sidecar_format);
    sidecar->view_desc.mipLevels = levels;
    sidecar->view_swizzle = 0x688;  // identity XYZW; binds swizzle via SlotForSwizzle
    sidecar->view = sidecar->texture->createTextureView(sidecar->view_desc);
    sidecar->slot = Video::AllocateTextureSlotLocked();
    if (!sidecar->view || sidecar->slot == kInvalidDescriptor) {
      if (sidecar->slot != UINT32_MAX && sidecar->slot != kInvalidDescriptor)
        Video::FreeTextureSlotLocked(sidecar->slot);
      Video::RetireLocked(std::move(sidecar->view));
      Video::RetireLocked(std::move(sidecar->texture));
      return UINT32_MAX;
    }
    Video::SetTextureSlotLocked(sidecar->slot, sidecar->texture.get(), sidecar->view.get());
    // One framebuffer per level, one sampled slot per level but the
    // last (the next level's source), as UpdateResolveMipsDirectLocked.
    sidecar->mip_targets.resize(levels);
    for (uint32_t level = 0; level < levels; ++level) {
      HostTexture::MipTarget &m = sidecar->mip_targets[level];
      plume::RenderTextureViewDesc level_desc = sidecar->view_desc;
      level_desc.mipSlice = level;
      level_desc.mipLevels = 1;
      level_desc.componentMapping = plume::RenderComponentMapping();
      m.view = sidecar->texture->createTextureView(level_desc);
      if (!m.view)
        break;
      const plume::RenderTexture *targets[] = {sidecar->texture.get()};
      const plume::RenderTextureView *views[] = {m.view.get()};
      plume::RenderFramebufferDesc fd(targets, 1);
      fd.colorAttachmentViews = views;
      m.framebuffer = State().device->createFramebuffer(fd);
      if (!m.framebuffer)
        break;
      m.slot = level + 1 < levels ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
      if (m.slot != kInvalidDescriptor && m.slot != UINT32_MAX)
        Video::SetTextureSlotLocked(m.slot, sidecar->texture.get(), m.view.get());
    }
    bool complete = true;
    for (uint32_t level = 0; level < levels; ++level)
      complete &= sidecar->mip_targets[level].framebuffer != nullptr &&
                  (level + 1 == levels || (sidecar->mip_targets[level].slot != UINT32_MAX &&
                                           sidecar->mip_targets[level].slot != kInvalidDescriptor));
    if (!complete) {
      Retire(*sidecar);
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 8)
        TW2_PortLog("[gen-mips] sidecar framebuffer/slot FAILED; guest level kept");
      return UINT32_MAX;
    }
    t.gen_mips = std::move(sidecar);
    t.gen_mips_levels = levels;
    t.gen_mips_bytes = bytes;
    t.gen_mips_hash = 0;
    g_gen_mips_bytes += bytes;
  }
  HostTexture &sidecar = *t.gen_mips;
  // Generate: level 0 exact copy of the guest texels, then 2x2 boxes.
  // Barrier shape mirrors UpdateResolveMipsDirectLocked.
  TransitionTextureLocked(&t, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(&sidecar, plume::RenderTextureLayout::COLOR_WRITE);
  uint32_t source = source_slot;
  for (uint32_t level = 0; level < levels; ++level) {
    const uint32_t width = std::max(1u, t.width >> level);
    const uint32_t height = std::max(1u, t.height >> level);
    if (level > 0)
      cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                    plume::RenderTextureBarrier(sidecar.texture.get(),
                                                plume::RenderTextureLayout::SHADER_READ));
    cmd->setFramebuffer(sidecar.mip_targets[level].framebuffer.get());
    Tw2GenMipsFullCoverClear(cmd, width, height, sidecar.host_format);  // mandate1231f: scissor is the full level
    cmd->setGraphicsPipelineLayout(State().utility_layout.get());
    cmd->setPipeline(pipeline);
    cmd->setGraphicsDescriptorSet(UtilityTextureSetLocked(State()), 0);
    cmd->setGraphicsDescriptorSet(UtilitySamplerSetLocked(State()), 1);
    cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(width), float(height)));
    cmd->setScissors(plume::RenderRect(0, 0, int32_t(width), int32_t(height)));
    UtilityPush push{};
    push.scale[0] = push.scale[1] = 1.0f;
    push.texture_index = source;
    push.sampler_index = kPointClampSamplerSlot;
    push.param0 = level == 0 ? 1.0f : 2.0f;
    // Mandate 1231g (checker/haze, default ON, escape
    // tw2-no-gen-mips-linear.txt): colour sidecars (RGBA8 from
    // BC1/BC2/BC3) generate levels > 0 with the linear-light,
    // alpha-weighted box (texture_mip_ps.glsl param1 1). The old
    // gamma-space mean darkened every generated level below the
    // level-0 average light and let transparent texels' RGB drag
    // foliage fringes down -- distant haze/darkness by
    // construction. Level 0 stays the exact copy (param1 0), and
    // normal/single-channel sidecars (R8G8/R8) keep the plain
    // mean: they are data, not colour. Resolve host levels are
    // untouched (their callers leave param1 0).
    static const bool no_linear_gen =
        TW2_FlagFilePresent("tw2-no-gen-mips-linear.txt");
    // work1019c: the escape run had no positive line -- silence was
    // indistinguishable from "no colour chain generated yet" or the
    // flag arriving after process start, so a
    // tw2-no-gen-mips-linear.txt A/B (gamma-space plain mean vs
    // linear-light alpha-weighted) could not be judged from its
    // log. Name the OFF state once, at the first colour level it
    // actually governs. Log-only.
    if (level > 0 && no_linear_gen &&
        sidecar_format == plume::RenderFormat::R8G8B8A8_UNORM) {
      static std::atomic<unsigned> linear_off_said{0};
      if (linear_off_said.fetch_add(1, std::memory_order_relaxed) == 0)
        TW2_PortLog("[gen-mips-linear] OFF (tw2-no-gen-mips-linear.txt): colour "
                    "chains generate gamma-space plain-mean levels; remove "
                    "the flag + restart to restore linear-light alpha-weighted");
    }
    if (level > 0 && !no_linear_gen &&
        sidecar_format == plume::RenderFormat::R8G8B8A8_UNORM) {
      push.param1 = 1.0f;
      static std::atomic<unsigned> linear_said{0};
      if (linear_said.fetch_add(1, std::memory_order_relaxed) == 0)
        TW2_PortLog("[gen-mips-linear] engaged: colour chains generate "
                    "linear-light alpha-weighted levels (escape "
                    "tw2-no-gen-mips-linear.txt)");
    }
    cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    cmd->drawInstanced(3, 1, 0, 0);
    source = sidecar.mip_targets[level].slot;
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(sidecar.texture.get(),
                                            plume::RenderTextureLayout::SHADER_READ));
  sidecar.layout = plume::RenderTextureLayout::SHADER_READ;
  if (override_diffuse) {
    static std::atomic<uint64_t> override_admitted{0};
    const uint64_t admitted_n =
        override_admitted.fetch_add(1, std::memory_order_relaxed) + 1;
    char line[224];
    std::snprintf(line, sizeof(line),
                  "[gen-mips-override] admitted %08X guest fmt %u %ux%u guest levels %u "
                  "sidecar levels %u (admitted %llu)",
                  t.guest_va, u32(t.guest_format), t.width, t.height, t.mip_levels, levels,
                  (unsigned long long)admitted_n);
    TW2_PortLog(line);
  }
  t.gen_mips_hash = t.content_hash;
  t.gen_mips_levels = levels;
  ++budget_count;
  budget_bytes += bytes;
  ++g_texture_epoch;  // other draws this frame rebind through the chain
  if (fx)
    fx->utility_drew = true;
  static std::atomic<unsigned> generated{0};
  const unsigned n = generated.fetch_add(1, std::memory_order_relaxed) + 1;
  if (wide_diffuse || normal_bc5 || bc2_diffuse || basemap_single || semantic_only ||
      bc3_chain || bc1_chain ||  // work790: wrap strips had class==levels and missed the suffix line
      largest > 1024 || largest < 256 ||
      !wrap_or_mirror || class_levels != levels ||
      n <= 16 || n % 64 == 0) {  // 652/653/654/1231c: admitted classes logged per VA
    char line[256];
    std::snprintf(line, sizeof(line),
                  "[gen-mips%s] %08X guest fmt %u host %u %ux%u levels %u class-levels %u "
                  "device-floor %u resident %llu MiB (#%u; escape tw2-no-gen-mips.txt)",
                  semantic_only   ? "-semantic"
                  : basemap_diffuse ? "-basemap"
                  : bc3_linear    ? "-wide"
                  : normal_bc5    ? "-normal"
                  : bc2_diffuse   ? "-bc2"
                  : basemap_single ? "-basemap-single"
                  : bc3_chain      ? "-bc3-chain"
                  : bc1_chain      ? "-bc1-chain"
                                   : "",
                  t.guest_va, u32(t.guest_format), u32(t.host_format), t.width, t.height, levels,
                  class_levels,
                  device_fetch.MinMipLevel(),
                  (unsigned long long)(g_gen_mips_bytes >> 20), n);
    TW2_PortLog(line);
  }
  const uint32_t slot = SlotForSwizzle(sidecar, eff_swizzle);
  if (slot == UINT32_MAX || slot == kInvalidDescriptor)
    return UINT32_MAX;
  if (fx)
    fx->transition[1] = &sidecar;
  levels_out = std::min(class_levels, levels);
  return slot;
}

}  // namespace

namespace {

// The host texture's levels in bytes, from its host format.
uint64_t HostTextureBytes(const HostTexture &t) {
  if (!t.texture)
    return 0;
  const uint32_t block = std::max(plume::RenderFormatBlockWidth(t.host_format), 1u);
  const uint64_t block_bytes = plume::RenderFormatSize(t.host_format);
  const uint32_t layers = t.stacked ? StackedLayers(t) : t.depth;
  uint64_t bytes = 0;
  for (uint32_t level = 0; level < t.mip_levels; ++level) {
    const uint64_t w = std::max(1u, t.alloc_width >> level);
    const uint64_t h = std::max(1u, t.alloc_height >> level);
    const uint64_t d = t.dimension == TextureDimension::Tex3D && !t.stacked
                           ? std::max(1u, t.depth >> level)
                           : layers;
    bytes += (w + block - 1) / block * ((h + block - 1) / block) * block_bytes * d;
  }
  if (t.words)
    bytes += HostTextureBytes(*t.words);
  if (t.movie_upload)  // tw2de (2026-12-24): the dedicated child's levels count too
    bytes += HostTextureBytes(*t.movie_upload);
  if (t.gen_mips)  // build 636: the sidecar chain counts toward pressure/eviction
    bytes += HostTextureBytes(*t.gen_mips);
  return bytes;
}

} // namespace

TextureMemory TextureMemoryLocked() {
  TextureMemory usage;
  usage.sampler_table_full = g_sampler_table_full.load(std::memory_order_relaxed);
  for (const auto &[va, t] : g_textures) {
    if (!t || !t->texture)
      continue;
    const uint64_t bytes = HostTextureBytes(*t);
    ++usage.textures;
    usage.bytes += bytes;
    if (t->render_target) {
      ++usage.resolve_targets;
      usage.resolve_bytes += bytes;
    }
  }
  return usage;
}

namespace {
uint32_t SamplerSlotUncached(const TextureFetch &fetch, RenderScale lod_scale,
                             uint32_t gen_levels);
} // namespace

uint32_t SamplerSlotLocked(const TextureFetch &fetch, RenderScale lod_scale,
                           uint32_t gen_levels) {
  // Every draw asks for each of its textures: remember the answer by the
  // fetch constant words the sampler state comes from (clamps in 0, filters,
  // anisotropy and LOD bias in 3, mip range in 4, border color in 5).
  struct Memo {
    bool valid = false;
    u32 words[4] = {};
    RenderScale lod_scale;
    uint32_t min_anisotropy = 1;
    uint32_t size_levels = 0;  // build 626 F5: the LOD clamp depends on it
    bool aniso_floor = false;  // build 629: eligibility is size/address, not in words
    uint32_t gen_levels = 0;   // build 636: sidecar levels open maxLOD, not in words
    uint32_t slot = 0;
  };
  static Memo memo[256];
  const uint32_t min_anisotropy = MinAnisotropy();
  // work736: key only the bits SamplerSlotUncached reads. The full words
  // also carry pitch/tiled (0), swizzle/exp-adjust (3), volume filters (4)
  // and the mip address (5), so two textures sharing one sampler state
  // almost never memo-hit and every bind paid the uncached desc build +
  // g_samplers hash lookup. Address modes are dword0 bits 10-18, filters
  // and anisotropy dword3 bits 19-27, mip range and LOD bias dword4 bits
  // 2-9 and 12-21, border colour dword5 bits 0-1 plus bit 2
  // force-border-alpha (work1024d, landed after work736 was authored:
  // SamplerSlotUncached reads it, so masking it out would memo-merge
  // transparent-black and opaque-black border samplers).
  const u32 words[4] = {fetch.dword[0] & (0x1FFu << 10), fetch.dword[3] & (0x1FFu << 19),
                        fetch.dword[4] & ((0xFFu << 2) | (0x3FFu << 12)), fetch.dword[5] & 7u};
  // Build 626 F5: size_levels as Create computes it; the clamped sampler
  // depends on it, and the fetch words above do not carry the size.
  u32 size_w = 0, size_h = 0, size_d = 0;
  fetch.Size(size_w, size_h, size_d);
  const u32 largest = std::max(
      {size_w, size_h, fetch.Dimension() == TextureDimension::Tex3D ? size_d : 1u});
  const uint32_t size_levels = 32 - uint32_t(std::countl_zero(std::max(largest, 1u)));
  // Build 629 (aniso floor eligibility (default-on), mirrored in
  // SamplerSlotUncached): large wrap/mirror linear textures only, so
  // menu atlases (clamp) never qualify. In the memo key because size
  // and address mode are not fully carried by the fetch words.
  static const bool aniso_floor_flag = !TW2_FlagFilePresent("tw2-no-aniso-floor.txt");
  // work750: mirror the clamp colour-format admission in
  // SamplerSlotUncached (fmt 6/18/19/20, >=256 below via largest).
  // work790: partition exactly on the uncached eligibility the
  // other memo key fields do not carry: its size gate is max(w,h)
  // (>=128 with a chain, >=256 single), not the Tex3D
  // depth-inclusive largest above (size_levels only). A
  // depth-driven key otherwise merged floored/unfloored binds
  // sharing words/size_levels/gen_levels. lod_scale and guest
  // aniso (dword 3) are keyed separately, so they stay out.
  const uint32_t largest_wh = std::max(size_w, size_h);
  const bool aniso_floor =
      aniso_floor_flag &&
      ((gen_levels > 1 && largest_wh >= 128) ||
       (largest_wh >= 256 &&
        (((fetch.Address(0) == TextureAddress::Wrap || fetch.Address(0) == TextureAddress::Mirror) &&
          (fetch.Address(1) == TextureAddress::Wrap || fetch.Address(1) == TextureAddress::Mirror)) ||
         u32(fetch.Format()) == 6u || u32(fetch.Format()) == 18u ||
         u32(fetch.Format()) == 19u || u32(fetch.Format()) == 20u))) &&
      fetch.MinFilter() != TextureFilter::Point && fetch.MagFilter() != TextureFilter::Point;
  Memo &entry = memo[(words[0] * 0x9E3779B1u ^ words[1] * 0x85EBCA6Bu ^ words[2] * 0xC2B2AE35u ^
                      words[3] ^ lod_scale.code * 0x27D4EB2Fu ^ size_levels * 0x165667B1u) >> 24];
  if (entry.valid && entry.lod_scale == lod_scale && entry.min_anisotropy == min_anisotropy &&
      entry.size_levels == size_levels && entry.aniso_floor == aniso_floor &&
      entry.gen_levels == gen_levels &&
      std::memcmp(entry.words, words, sizeof(words)) == 0)
    return entry.slot;
  const uint32_t slot = SamplerSlotUncached(fetch, lod_scale, gen_levels);
  entry.valid = true;
  std::memcpy(entry.words, words, sizeof(words));
  entry.lod_scale = lod_scale;
  entry.min_anisotropy = min_anisotropy;
  entry.size_levels = size_levels;
  entry.aniso_floor = aniso_floor;
  entry.gen_levels = gen_levels;
  entry.slot = slot;
  return slot;
}

namespace {

// The sampler slot for the fetch constant's sampler state, created the first
// time it is asked for.
uint32_t SamplerSlotUncached(const TextureFetch &fetch, RenderScale lod_scale,
                             uint32_t gen_levels) {
  auto address = [](TextureAddress mode) {
    switch (mode) {
    case TextureAddress::Wrap:
      return plume::RenderTextureAddressMode::WRAP;
    case TextureAddress::Mirror:
      return plume::RenderTextureAddressMode::MIRROR;
    case TextureAddress::Border:
    case TextureAddress::MirrorOnceBorder:
      return plume::RenderTextureAddressMode::BORDER;
    case TextureAddress::MirrorOnce:
    case TextureAddress::MirrorOnceBorderHalf:
      return plume::RenderTextureAddressMode::MIRROR_ONCE;
    default:
      return plume::RenderTextureAddressMode::CLAMP;
    }
  };
  auto filter = [](TextureFilter f) {
    return f == TextureFilter::Point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
  };

  plume::RenderSamplerDesc desc;
  desc.addressU = address(fetch.Address(0));
  desc.addressV = address(fetch.Address(1));
  desc.addressW = address(fetch.Address(2));
  desc.magFilter = filter(fetch.MagFilter());
  desc.minFilter = filter(fetch.MinFilter());
  desc.mipmapMode = fetch.MipFilter() == TextureFilter::Point ? plume::RenderMipmapMode::NEAREST
                                                              : plume::RenderMipmapMode::LINEAR;
  // MaxAnisotropy stores 2..5 for ratios 2:1..16:1 (its table at 0x82003E38).
  const uint32_t aniso = fetch.Anisotropy();
  desc.anisotropyEnabled = aniso > 1 && aniso <= 5;
  desc.maxAnisotropy = desc.anisotropyEnabled ? (1u << (aniso - 1)) : 1;
  // renut_anisotropic_filtering: the least a mipmapped, linearly filtered
  // texture gets (render targets' host levels keep their own filtering).
  const uint32_t min_anisotropy = MinAnisotropy();
  if (min_anisotropy > desc.maxAnisotropy && lod_scale.code == 0 &&
      desc.minFilter == plume::RenderFilter::LINEAR &&
      desc.magFilter == plume::RenderFilter::LINEAR &&
      fetch.MipFilter() != TextureFilter::BaseMap &&
      (fetch.MaxMipLevel() > fetch.MinMipLevel() || gen_levels > 1)) {
    desc.anisotropyEnabled = true;
    desc.maxAnisotropy = min_anisotropy;
  }
  desc.minLOD = float(fetch.MinMipLevel());
  desc.maxLOD = fetch.MipFilter() == TextureFilter::BaseMap ? float(fetch.MinMipLevel())
                                                            : float(fetch.MaxMipLevel());
  // tw2de (build 626, F5): clamp maxLOD to the levels the guest size
  // actually has. Create allocates min(MaxMipLevel+1, size_levels) host
  // levels; a header declaring MaxMipLevel past the size otherwise lets
  // the sampler reach uninitialised host levels at distance -- noise
  // that moves with the camera. size_levels mirrors Create exactly
  // (depth counts only for Tex3D; a cube's 6 faces are not levels).
  // Identity when MaxMipLevel is within the size (the 623 census:
  // every bind mips 0..0). Skipped for lod_scale resolve destinations,
  // whose LOD range is overwritten from the host scale below. The
  // sampler cache key and the SamplerSlotLocked memo both carry the
  // clamped result / size_levels, or a sampler clamped for one size
  // would be reused for another. Escape: tw2-no-lod-clamp.txt (restart
  // to toggle). Log: [lod-clamp] capped.
  static const bool no_lod_clamp = TW2_FlagFilePresent("tw2-no-lod-clamp.txt");
  if (!no_lod_clamp && lod_scale.Factor() <= 1.0f) {
    u32 lod_w = 0, lod_h = 0, lod_d = 0;
    fetch.Size(lod_w, lod_h, lod_d);
    const u32 largest = std::max(
        {lod_w, lod_h, fetch.Dimension() == TextureDimension::Tex3D ? lod_d : 1u});
    const u32 size_levels = 32 - u32(std::countl_zero(std::max(largest, 1u)));
    const float max_level = float(size_levels - 1);
    if (desc.maxLOD > max_level) {
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
        char line[220];
        std::snprintf(line, sizeof(line),
                      "[lod-clamp] sampler maxLOD %g -> %g (guest %ux%ux%u has %u levels; "
                      "escape tw2-no-lod-clamp.txt)",
                      double(desc.maxLOD), double(max_level), lod_w, lod_h, lod_d, size_levels);
        TW2_PortLog(line);
      }
      desc.maxLOD = max_level;
    }
    if (desc.minLOD > desc.maxLOD)
      desc.minLOD = desc.maxLOD;
  }
  // tw2de (2026-12-23, batch 5a G6): guest Min > Max made minLOD > maxLOD, an invalid
  // Vulkan sampler (VUID-VkSamplerCreateInfo-minLod-01973) whose creation failure
  // silently fell back to linear-clamp. Clamp to a valid sampler and say so once.
  if (desc.maxLOD < desc.minLOD) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "sampler LOD range clamped: min mip %u max mip %u mip filter %u (maxLOD raised to minLOD)",
                    fetch.MinMipLevel(), fetch.MaxMipLevel(), u32(fetch.MipFilter()));
      TW2_PortLog(line);
    }
    desc.maxLOD = desc.minLOD;
  }
  // Build 636 (gen-mips): the sidecar really has gen_levels levels, so
  // maxLOD opens to the last of them (the device fetch declares 0..0
  // and the clamp above kept it there). minLOD keeps the device
  // finest-LOD floor, clamped into the chain. The g_samplers key
  // carries the effective min/max LOD, so this sampler cannot collide
  // with the plain bind's.
  if (gen_levels > 1) {
    desc.maxLOD = float(gen_levels - 1);
    desc.minLOD = std::min(desc.minLOD, desc.maxLOD);
    if (fetch.MipFilter() != TextureFilter::Point)
      desc.mipmapMode = plume::RenderMipmapMode::LINEAR;
  }
  // MipMapLodBias stores bias * 32; clamp to the usual device maxSamplerLodBias.
  desc.mipLODBias = std::clamp(float(fetch.LodBias()) / 32.0f, -15.0f, 15.0f);
  // Mandate 1231f opt-in A/B (default OFF): tw2-mip-bias-plus.txt
  // adds +0.5 LOD bias to generated-chain binds only. If the
  // remaining checker is LOD selection sitting half a level too
  // sharp for the box chain, shimmer drops visibly and haze grows
  // a little; if nothing changes, LOD selection is cleared and the
  // checker is content/present-side. Chain binds only, so AO/
  // shadow/menu samplers are untouched; the sampler key gains a
  // bit below and the memo already carries gen_levels.
  static const bool mip_bias_plus = TW2_FlagFilePresent("tw2-mip-bias-plus.txt");
  const bool bias_plus_applied = mip_bias_plus && gen_levels > 1;
  if (bias_plus_applied) {
    desc.mipLODBias = std::clamp(desc.mipLODBias + 0.5f, -15.0f, 15.0f);
    static std::atomic<unsigned> bias_said{0};
    if (bias_said.fetch_add(1, std::memory_order_relaxed) < 2)
      TW2_PortLog("[mip-bias-plus] engaged (opt-in diagnostic, remove "
                  "tw2-mip-bias-plus.txt to restore)");
  }
  // Build 629 (aniso floor, default-on, escape tw2-no-aniso-floor.txt): the min-anisotropy gate above requires MaxMipLevel >
  // MinMipLevel, which never fires on single-level world textures, so
  // grazing fence/tree/rock surfaces sample at <=2x with no mips --
  // guaranteed shimmer. Floors eligible samplers at 8x
  // (eligibility mirrored in SamplerSlotLocked's memo). The sampler
  // cache key already carries maxAnisotropy.
  {
    static const bool aniso_floor_flag = !TW2_FlagFilePresent("tw2-no-aniso-floor.txt");
    // Mandate 688: name a disabled floor in the log. 687 ran with
    // tw2-no-aniso-floor.txt present in the game folder, so the
    // default-on floor never engaged and checkerboard persistence
    // that run convicted nothing; the absence of [aniso-floor]
    // was the only tell. Log-only, once.
    if (!aniso_floor_flag) {
      static std::atomic<unsigned> aniso_off_said{0};
      if (aniso_off_said.fetch_add(1, std::memory_order_relaxed) < 1)
        TW2_PortLog("[aniso-floor] DISABLED by tw2-no-aniso-floor.txt "
                    "(default-on floor off this run; remove the flag "
                    "to restore 4x/8x grazing aniso)");
    }
    // Round691: the <8 gate made tw2-aniso-16x.txt a no-op on binds
    // whose guest aniso is already 8x (the grazing-ground class the
    // A/B exists to price). Read the opt-in before the gate and let
    // it raise guest-8 to 16; baseline (no opt-in) is byte-identical
    // behaviour. Escapes unchanged: tw2-no-aniso-floor.txt kills the
    // floor, tw2-no-aniso-8x.txt still wins over 16x below.
    static const bool aniso_16x_gate = TW2_FlagFilePresent("tw2-aniso-16x.txt");
    if (aniso_floor_flag && lod_scale.code == 0 &&
        desc.maxAnisotropy < (aniso_16x_gate ? 16u : 8u) &&
        desc.minFilter == plume::RenderFilter::LINEAR &&
        desc.magFilter == plume::RenderFilter::LINEAR &&
        // Build 648: an opened bind (gen_levels > 1, incl. the
        // clamp-addressed terrain diffuse) qualifies for the floor
        // even without wrap/mirror; single-level/menu binds keep the
        // address gate whole. Memo key already carries gen_levels.
        // work750: the 694 log's large linear single-level population
        // is entirely clamp-addressed colour (fmt6 1025x1025 terrain
        // splat input, fmt20 256x256 alpha-mask; zero wrap binds), so
        // the address gate left exactly the grazing ground inputs at
        // guest aniso with no chain to tap. Admit clamp single-level
        // colour formats (6/18/19/20) at the existing >=256 size gate
        // below; depth/shadow (22/23/24), float data (38) and movie
        // (2) stay out, so shadow PCF and RT-data samplers cannot
        // move. Menu atlases of this shape are axis-aligned, where
        // aniso is near-identity. Escape tw2-no-aniso-floor.txt
        // (already registered) restores the gate whole.
        (gen_levels > 1 ||
         ((desc.addressU == plume::RenderTextureAddressMode::WRAP ||
           desc.addressU == plume::RenderTextureAddressMode::MIRROR) &&
          (desc.addressV == plume::RenderTextureAddressMode::WRAP ||
           desc.addressV == plume::RenderTextureAddressMode::MIRROR)) ||
         (u32(fetch.Format()) == 6u || u32(fetch.Format()) == 18u ||
          u32(fetch.Format()) == 19u || u32(fetch.Format()) == 20u))) {
      u32 af_w = 0, af_h = 0, af_d = 0;
      fetch.Size(af_w, af_h, af_d);
      // Build 653: a generated chain (gen_levels > 1) qualifies at
      // 128 too -- the named BC3 BaseMap population is 128/256 and
      // grazing ground is exactly where aniso matters; the memo key
      // already carries gen_levels + size_levels, so no sampler
      // collision with the plain bind. Escape tw2-no-aniso-floor.txt.
      if (std::max(af_w, af_h) >= (gen_levels > 1 ? 128u : 256u)) {
        desc.anisotropyEnabled = true;
        // Mandate 1231 checker/haze: a bind with a real chain to tap
        // (gen_levels > 1: gen-mips sidecar or LOD-opened guest chain)
        // floors at 8x -- grazing ground/rock is where the checker
        // shimmer lives and 4x was set in 638 before chains existed.
        // Single-level binds keep the 4x floor (aniso without levels
        // mostly costs bandwidth). Never downgrade the guest. Escape
        // tw2-no-aniso-8x.txt restores 4x everywhere; the memo key
        // already carries gen_levels, so no sampler collision.
        static const bool no_aniso_8x = TW2_FlagFilePresent("tw2-no-aniso-8x.txt");
        // Mandate 1231f opt-in A/B (default OFF): tw2-aniso-16x.txt
        // floors chain binds at 16x instead of 8x -- grazing ground
        // is the remaining haze/checker field and Adreno aniso is
        // bandwidth, not ALU; pricing it costs one restart, no
        // download. tw2-no-aniso-8x.txt still wins (4x everywhere).
        static const bool aniso_16x = TW2_FlagFilePresent("tw2-aniso-16x.txt");
        const uint32_t floor =
            (gen_levels > 1 && !no_aniso_8x) ? (aniso_16x ? 16u : 8u) : 4u;
        desc.maxAnisotropy = std::max(desc.maxAnisotropy, floor);
        static std::atomic<unsigned> aniso_said{0};
        if (aniso_said.fetch_add(1, std::memory_order_relaxed) < 4)
          TW2_PortLog("[aniso-floor] engaged: eligible world sampler floored to 4x "
                      "(8x with a mip chain, 16x under tw2-aniso-16x.txt; "
                      "default-on, escapes tw2-no-aniso-floor.txt "
                      "tw2-no-aniso-8x.txt)");
      }
    }
  }
  desc.maxAnisotropy = std::min(desc.maxAnisotropy, 16u);
  // A resolve destination with host levels (HostTexture::extra_levels) has
  // the guest's one level: a filtered fetch reaches the host level whose
  // texel is the guest's, blending between them; a point fetch stays at the
  // guest texel it hits.
  if (lod_scale.Factor() > 1.0f) {
    desc.minLOD = 0.0f;
    if (desc.minFilter == plume::RenderFilter::LINEAR) {
      desc.maxLOD = std::log2(lod_scale.Factor());
      desc.mipmapMode = plume::RenderMipmapMode::LINEAR;
    } else {
      desc.maxLOD = 0.0f;
    }
  }
  // BorderColor: 0 transparent black, 1 white (texture_layout.h).
  // work1024d: dword 5 bit 2 forces the border alpha to 1
  // (rexglue xenos_console T-BORDERW/T-EXPSWZ bcw/force-alpha);
  // it was ignored, so bc0+force sampled transparent black where
  // the guest asked opaque black -- wrong edge alpha on any
  // border-axis bind (shadow/AO/RT fringe, alpha-mask edges).
  // work1025d: bc2/3 decoded from the same T-BORDERW fixture
  // (fully-outside rows): they are the YUV-video blacks, bc2 =
  // (128,16,128)/255 and bc3 = (16,128,128)/255 in result xyz,
  // alpha 0 with bcw clear and 1 with it set -- not the opaque
  // black guessed since work1023d. Plume's enum has no custom
  // colour (exact RGB needs VK_EXT_custom_border_color, device
  // support unproven, not shipped blind), so RGB stays the black
  // approximation either way; the alpha half is exact and free:
  // bc2/3 without force now sample transparent, not opaque,
  // black. RGB-only binds (shadow/AO) are identity; alpha-
  // consuming edge binds get the guest alpha. Memo words carry
  // dword 5 and the g_samplers key carries desc.borderColor, so
  // bc2/3-noforce merging with bc0-noforce is exact, no collision.
  const bool force_border_alpha1024 = ((fetch.dword[5] >> 2) & 1u) != 0;
  switch (fetch.BorderColor()) {
  case 1:
    desc.borderColor = plume::RenderBorderColor::OPAQUE_WHITE;
    break;
  case 0:
  default:  // bc2/3 YUV blacks: alpha follows the force bit (above)
    desc.borderColor = force_border_alpha1024
                           ? plume::RenderBorderColor::OPAQUE_BLACK
                           : plume::RenderBorderColor::TRANSPARENT_BLACK;
    break;
  }

  // work1020d checker/haze census (log-only, no behaviour change, no
  // flag): every held checker census counts guest intent (fetch
  // class, guest bias/aniso in checker1013/753/1008), never the
  // effective sampler this function actually builds after the LOD
  // clamp, gen_levels open, aniso floors, bias clamp/plus and
  // lod_scale overwrite above. A construction-side hole (chain bind
  // reaching a maxLOD 0 sampler, aniso floor missing a linear chain
  // state, negative-bias population DXVK-style clamp would price)
  // therefore read as clean in every prior log. Count distinct
  // requested states reaching construction (SamplerSlotLocked memo
  // and g_samplers hits bypass this, so the denominator is states,
  // not binds/draws -- pair with checker1013 bind weight, do not
  // divide one by the other). lod0-gen is an invariant check: gen>1
  // sets maxLOD=gen-1 above, so only a point-min lod_scale resolve
  // may land there. Summary log-spaced; table-full is the existing
  // distinct-state fallback counter.
  {
    static std::atomic<unsigned long long> s1020_total{0}, s1020_chain{0},
        s1020_lod0_linear{0}, s1020_lod0_gen{0}, s1020_mip_nearest{0},
        s1020_aniso1{0}, s1020_aniso24{0}, s1020_aniso8{0},
        s1020_aniso16{0}, s1020_aniso1_chain{0}, s1020_bias_neg{0},
        s1020_bias_le_m1{0}, s1020_bias_pos{0}, s1020_minlod{0},
        s1020_lodscale{0};
    const unsigned long long n1020 =
        s1020_total.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool linear1020 =
        desc.minFilter == plume::RenderFilter::LINEAR &&
        desc.magFilter == plume::RenderFilter::LINEAR;
    if (desc.maxLOD > 0.0f)
      s1020_chain.fetch_add(1, std::memory_order_relaxed);
    if (desc.maxLOD == 0.0f && linear1020 && gen_levels <= 1)
      s1020_lod0_linear.fetch_add(1, std::memory_order_relaxed);
    if (desc.maxLOD == 0.0f && gen_levels > 1)
      s1020_lod0_gen.fetch_add(1, std::memory_order_relaxed);
    if (desc.maxLOD > 0.0f &&
        desc.mipmapMode == plume::RenderMipmapMode::NEAREST)
      s1020_mip_nearest.fetch_add(1, std::memory_order_relaxed);
    if (desc.maxAnisotropy <= 1)
      s1020_aniso1.fetch_add(1, std::memory_order_relaxed);
    else if (desc.maxAnisotropy <= 4)
      s1020_aniso24.fetch_add(1, std::memory_order_relaxed);
    else if (desc.maxAnisotropy <= 8)
      s1020_aniso8.fetch_add(1, std::memory_order_relaxed);
    else
      s1020_aniso16.fetch_add(1, std::memory_order_relaxed);
    if (desc.maxLOD > 0.0f && linear1020 && desc.maxAnisotropy <= 1)
      s1020_aniso1_chain.fetch_add(1, std::memory_order_relaxed);
    if (desc.mipLODBias < -0.01f)
      s1020_bias_neg.fetch_add(1, std::memory_order_relaxed);
    if (desc.mipLODBias <= -1.0f)
      s1020_bias_le_m1.fetch_add(1, std::memory_order_relaxed);
    if (desc.mipLODBias > 0.01f)
      s1020_bias_pos.fetch_add(1, std::memory_order_relaxed);
    if (desc.minLOD > 0.0f)
      s1020_minlod.fetch_add(1, std::memory_order_relaxed);
    if (lod_scale.code != 0)
      s1020_lodscale.fetch_add(1, std::memory_order_relaxed);
    // work1023d checker/haze census (log-only, no behaviour change,
    // no flag): the guest->plume address mapping above is lossy for
    // MirrorOnceBorder (-> BORDER, mirror lost), MirrorOnceBorderHalf
    // (-> MIRROR_ONCE, border/half lost) and the default arm (clamp
    // and half-border both -> CLAMP); BorderColor 2/3 are the
    // YUV-video blacks (work1025d, T-BORDERW) approximated as black
    // RGB with exact alpha, so their population still prices the
    // custom-border-colour slice.
    // Named since work702/703/707/719 with no occurrence evidence;
    // sampler1020 counts filters/LOD/aniso/bias but no address mode,
    // so a shadow/AO/RT edge population sampling a wrong edge colour
    // (fringe/checker at cascade and composite borders, haze bleed)
    // reads clean in every held log. Count raw guest modes per axis
    // (histogram resolves the half-border value whatever its enum
    // name), the named lossy cells, border-axis x border-colour, and
    // linear/chain subsets where an edge blend is actually visible.
    // Same states-not-binds denominator as sampler1020 (memo and
    // g_samplers hits bypass construction): occurrence > 0 prices
    // existence, shares are state shares, not screen shares.
    {
      static std::atomic<unsigned long long> a1023_mode[8]{};
      static std::atomic<unsigned long long> a1023_lossy{0},
          a1023_border{0}, a1023_border_bc01{0}, a1023_border_bc23{0},
          a1023_mirror_once{0}, a1023_default_axis{0},
          a1023_lossy_linear{0}, a1023_border_linear{0},
          a1023_lossy_chain{0}, a1023_named{0},
          a1024_force_border{0}, a1024_force_bc0{0},
          a1024_w_irrelevant{0}, a1025_bc23_noforce{0};
      bool lossy1023 = false, border1023 = false, mirror1023 = false,
           default1023 = false;
      // work1024d: count only axes the guest dimension samples.
      // addr1023 as held counted W on every state, so a 2D/cube
      // bind whose unused W mode is Border/MirrorOnceBorder read
      // as a priced lossy/border state it can never sample
      // (Vulkan wrapping: k only for 3D; cube j is face coords).
      // Tex1D samples U only; stacked Tex2D and Tex3D sample W
      // (layer/depth axis). The unused-W population is counted
      // separately so the correction itself is priced. This
      // census has not ridden a build yet, so no log comparability
      // is lost by fixing the denominator before first use.
      const int axes1024 =
          fetch.Dimension() == TextureDimension::Tex1D
              ? 1
              : (fetch.Dimension() == TextureDimension::Tex3D ||
                         fetch.Stacked()
                     ? 3
                     : 2);
      if (axes1024 < 3 &&
          (fetch.Address(2) == TextureAddress::Border ||
           fetch.Address(2) == TextureAddress::MirrorOnceBorder ||
           fetch.Address(2) == TextureAddress::MirrorOnceBorderHalf))
        a1024_w_irrelevant.fetch_add(1, std::memory_order_relaxed);
      for (int axis = 0; axis < axes1024; ++axis) {
        const TextureAddress mode1023 = fetch.Address(axis);
        const uint32_t raw1023 = u32(mode1023);
        if (raw1023 < 8)
          a1023_mode[raw1023].fetch_add(1, std::memory_order_relaxed);
        lossy1023 = lossy1023 ||
                    mode1023 == TextureAddress::MirrorOnceBorder ||
                    mode1023 == TextureAddress::MirrorOnceBorderHalf;
        border1023 = border1023 || mode1023 == TextureAddress::Border ||
                     mode1023 == TextureAddress::MirrorOnceBorder;
        mirror1023 = mirror1023 || mode1023 == TextureAddress::MirrorOnce ||
                     mode1023 == TextureAddress::MirrorOnceBorderHalf;
        default1023 = default1023 ||
                      (mode1023 != TextureAddress::Wrap &&
                       mode1023 != TextureAddress::Mirror &&
                       mode1023 != TextureAddress::Border &&
                       mode1023 != TextureAddress::MirrorOnceBorder &&
                       mode1023 != TextureAddress::MirrorOnce &&
                       mode1023 != TextureAddress::MirrorOnceBorderHalf);
      }
      const uint32_t bc1023 = u32(fetch.BorderColor());
      if (lossy1023) {
        a1023_lossy.fetch_add(1, std::memory_order_relaxed);
        if (linear1020)
          a1023_lossy_linear.fetch_add(1, std::memory_order_relaxed);
        if (desc.maxLOD > 0.0f)
          a1023_lossy_chain.fetch_add(1, std::memory_order_relaxed);
      }
      if (border1023) {
        a1023_border.fetch_add(1, std::memory_order_relaxed);
        if (bc1023 <= 1)
          a1023_border_bc01.fetch_add(1, std::memory_order_relaxed);
        else
          a1023_border_bc23.fetch_add(1, std::memory_order_relaxed);
        if (linear1020)
          a1023_border_linear.fetch_add(1, std::memory_order_relaxed);
        // work1024d priced cell for the force-alpha fix above:
        // border-axis states where it actually changed the sampler
        // (bc0+force), beside all force-alpha border states.
        if (force_border_alpha1024) {
          a1024_force_border.fetch_add(1, std::memory_order_relaxed);
          if (bc1023 == 0)
            a1024_force_bc0.fetch_add(1, std::memory_order_relaxed);
        } else if (bc1023 >= 2) {
          // work1025d priced cell: border-axis bc2/3 states whose
          // sampler alpha this delta changed (opaque -> transparent
          // black); ~0 means the fix is identity on device.
          a1025_bc23_noforce.fetch_add(1, std::memory_order_relaxed);
        }
      }
      if (mirror1023)
        a1023_mirror_once.fetch_add(1, std::memory_order_relaxed);
      if (default1023)
        a1023_default_axis.fetch_add(1, std::memory_order_relaxed);
      if ((lossy1023 || (border1023 && bc1023 >= 2) ||
           (border1023 && bc1023 == 0 && force_border_alpha1024)) &&
          a1023_named.fetch_add(1, std::memory_order_relaxed) < 16) {
        u32 w1023 = 0, h1023 = 0, d1023 = 0;
        fetch.Size(w1023, h1023, d1023);
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[addr1023] named fmt %u %ux%ux%u modes %u/%u/%u "
                      "border-color %u force-alpha %d dim %u stacked %d "
                      "linear %d maxLOD %.1f gen %u",
                      u32(fetch.Format()), w1023, h1023, d1023,
                      u32(fetch.Address(0)), u32(fetch.Address(1)),
                      u32(fetch.Address(2)), bc1023,
                      force_border_alpha1024 ? 1 : 0,
                      u32(fetch.Dimension()), fetch.Stacked() ? 1 : 0,
                      linear1020 ? 1 : 0,
                      double(desc.maxLOD), gen_levels);
        TW2_PortLog(line);
      }
      if (n1020 == 1 || n1020 == 100 || n1020 == 1000 ||
          n1020 == 10000 || n1020 % 100000 == 0) {
        auto load1023 = [](const std::atomic<unsigned long long> &a) {
          return (unsigned long long)a.load(std::memory_order_relaxed);
        };
        char line[640];
        std::snprintf(
            line, sizeof(line),
            "[addr1023] states %llu axis-modes %llu/%llu/%llu/%llu/"
            "%llu/%llu/%llu/%llu lossy %llu lossy-linear %llu "
            "lossy-chain %llu border %llu border-bc01 %llu "
            "border-bc23 %llu border-linear %llu mirror-once %llu "
            "default-axis %llu force-border %llu force-bc0 %llu "
            "w-irrelevant %llu bc23-noforce %llu "
            "(address census, log-only)",
            n1020, load1023(a1023_mode[0]), load1023(a1023_mode[1]),
            load1023(a1023_mode[2]), load1023(a1023_mode[3]),
            load1023(a1023_mode[4]), load1023(a1023_mode[5]),
            load1023(a1023_mode[6]), load1023(a1023_mode[7]),
            load1023(a1023_lossy), load1023(a1023_lossy_linear),
            load1023(a1023_lossy_chain), load1023(a1023_border),
            load1023(a1023_border_bc01), load1023(a1023_border_bc23),
            load1023(a1023_border_linear), load1023(a1023_mirror_once),
            load1023(a1023_default_axis), load1023(a1024_force_border),
            load1023(a1024_force_bc0), load1023(a1024_w_irrelevant),
            load1023(a1025_bc23_noforce));
        TW2_PortLog(line);
      }
    }
    // work1026d checker/haze census (log-only, no behaviour change,
    // no flag): the fetch constant's gradient exponent biases
    // (dword 4 bits 22-26 horizontal, 27-31 vertical, signed;
    // rexglue texture_fetch_field.h, named work1025d) are read
    // nowhere in the tree -- no sampler field, no shader gradient
    // scaling -- so a guest bind asking the console to scale its
    // implicit gradients by 2^h / 2^v samples here at the unscaled
    // footprint: LOD off by the bias (checker shimmer if the guest
    // asked coarser, haze if finer), and an h != v bind also gets
    // the wrong anisotropic footprint shape. Vulkan has no sampler
    // gradient-bias field, so the fix shape depends on the
    // population this prices: h == v != 0 is exactly a mipLODBias
    // shift (sampler-level, key gains the bits); h != v needs
    // shader-side textureGrad scaling. Count distinct requested
    // states (same states-not-binds denominator as sampler1020 /
    // addr1023; the memo carries dword 4 whole, so a gradient-only
    // difference still reaches construction and is counted, while
    // g_samplers merging it away is the defect being priced).
    // linear-chain is the visible cell: point/BaseMap and
    // maxLOD 0 states cannot show a footprint error.
    {
      const int h_grad1026 = int32_t(fetch.dword[4] << 5) >> 27;
      const int v_grad1026 = int32_t(fetch.dword[4] << 0) >> 27;
      static std::atomic<unsigned long long> g1026_nonzero{0},
          g1026_equal{0}, g1026_unequal{0}, g1026_linear_chain{0},
          g1026_gen{0}, g1026_pos{0}, g1026_neg{0}, g1026_big{0},
          g1026_named{0};
      if (h_grad1026 != 0 || v_grad1026 != 0) {
        g1026_nonzero.fetch_add(1, std::memory_order_relaxed);
        if (h_grad1026 == v_grad1026)
          g1026_equal.fetch_add(1, std::memory_order_relaxed);
        else
          g1026_unequal.fetch_add(1, std::memory_order_relaxed);
        if (linear1020 && desc.maxLOD > 0.0f)
          g1026_linear_chain.fetch_add(1, std::memory_order_relaxed);
        if (gen_levels > 1)
          g1026_gen.fetch_add(1, std::memory_order_relaxed);
        if (h_grad1026 > 0 || v_grad1026 > 0)
          g1026_pos.fetch_add(1, std::memory_order_relaxed);
        if (h_grad1026 < 0 || v_grad1026 < 0)
          g1026_neg.fetch_add(1, std::memory_order_relaxed);
        if (h_grad1026 >= 2 || h_grad1026 <= -2 || v_grad1026 >= 2 ||
            v_grad1026 <= -2)
          g1026_big.fetch_add(1, std::memory_order_relaxed);
        if (g1026_named.fetch_add(1, std::memory_order_relaxed) < 16) {
          u32 w1026 = 0, h1026 = 0, d1026 = 0;
          fetch.Size(w1026, h1026, d1026);
          char line[320];
          std::snprintf(line, sizeof(line),
                        "[grad1026] named fmt %u %ux%ux%u h-grad %d v-grad %d "
                        "lod-bias %d aniso %u maxLOD %.1f gen %u linear %d "
                        "modes %u/%u",
                        u32(fetch.Format()), w1026, h1026, d1026,
                        h_grad1026, v_grad1026, int(fetch.LodBias()),
                        desc.maxAnisotropy, double(desc.maxLOD), gen_levels,
                        linear1020 ? 1 : 0, u32(fetch.Address(0)),
                        u32(fetch.Address(1)));
          TW2_PortLog(line);
        }
      }
      if (n1020 == 1 || n1020 == 100 || n1020 == 1000 ||
          n1020 == 10000 || n1020 % 100000 == 0) {
        auto load1026 = [](const std::atomic<unsigned long long> &a) {
          return (unsigned long long)a.load(std::memory_order_relaxed);
        };
        char line[448];
        std::snprintf(line, sizeof(line),
                      "[grad1026] states %llu nonzero %llu equal %llu "
                      "unequal %llu linear-chain %llu gen %llu pos %llu "
                      "neg %llu big %llu "
                      "(gradient-bias census, log-only)",
                      n1020, load1026(g1026_nonzero),
                      load1026(g1026_equal), load1026(g1026_unequal),
                      load1026(g1026_linear_chain), load1026(g1026_gen),
                      load1026(g1026_pos), load1026(g1026_neg),
                      load1026(g1026_big));
        TW2_PortLog(line);
      }
    }
    // work1027d checker/haze census (log-only, no behaviour change,
    // no flag): sampler1020 counts the EFFECTIVE sampler, which masks
    // three raw guest filter cells no census has priced. (1) Guest
    // aniso is a 3-bit field (dword 3 bits 25-27); construction maps
    // only 2..5 to 2x..16x, so a raw 6/7 bind silently drops to 1x
    // (then the aniso floor may raise it to 8x, hiding the drop) and
    // raw 1 is indistinguishable from raw 0. (2) Mag/min/mip filters
    // are 2-bit; value 3 has no named arm here -- filter() maps any
    // non-Point mag/min to LINEAR and a non-Point/BaseMap mip to
    // LINEAR mipmap mode with the guest maxLOD, so a raw-3 population
    // reads as ordinary linear in every held log. (3) Anisotropy is
    // enabled from the guest field (and by the floor) without a
    // mip-linear condition: a point-mip chain bind (gen_levels keeps
    // NEAREST mipmap mode for MipFilter::Point) or a point min/mag
    // bind can reach Vulkan with anisotropyEnable + NEAREST, the
    // corner the Vulkan spec warns vendors interpret inconsistently
    // -- Turnip may tap anisotropically at the nearest level or
    // ignore aniso, neither priced. Same states-not-binds
    // denominator as sampler1020/addr1023/grad1026. Kill gates in
    // the work1027d report; no mapping is flipped blind.
    {
      const uint32_t raw_aniso1027 = fetch.Anisotropy();
      const uint32_t raw_mag1027 = u32(fetch.MagFilter());
      const uint32_t raw_min1027 = u32(fetch.MinFilter());
      const uint32_t raw_mip1027 = u32(fetch.MipFilter());
      static std::atomic<unsigned long long> f1027_aniso[8]{};
      static std::atomic<unsigned long long> f1027_mag3{0}, f1027_min3{0},
          f1027_mip3{0}, f1027_aniso67_chain{0}, f1027_point_aniso{0},
          f1027_mipnearest_aniso{0}, f1027_named{0};
      if (raw_aniso1027 < 8)
        f1027_aniso[raw_aniso1027].fetch_add(1, std::memory_order_relaxed);
      if (raw_mag1027 == 3)
        f1027_mag3.fetch_add(1, std::memory_order_relaxed);
      if (raw_min1027 == 3)
        f1027_min3.fetch_add(1, std::memory_order_relaxed);
      if (raw_mip1027 == 3)
        f1027_mip3.fetch_add(1, std::memory_order_relaxed);
      const bool chain1027 = desc.maxLOD > 0.0f;
      if (raw_aniso1027 >= 6 && linear1020 && chain1027)
        f1027_aniso67_chain.fetch_add(1, std::memory_order_relaxed);
      const bool point_aniso1027 =
          desc.anisotropyEnabled && desc.maxAnisotropy > 1 && chain1027 &&
          (desc.minFilter == plume::RenderFilter::NEAREST ||
           desc.magFilter == plume::RenderFilter::NEAREST);
      if (point_aniso1027)
        f1027_point_aniso.fetch_add(1, std::memory_order_relaxed);
      const bool mipnearest_aniso1027 =
          desc.anisotropyEnabled && desc.maxAnisotropy > 1 && chain1027 &&
          desc.mipmapMode == plume::RenderMipmapMode::NEAREST;
      if (mipnearest_aniso1027)
        f1027_mipnearest_aniso.fetch_add(1, std::memory_order_relaxed);
      if ((raw_aniso1027 >= 6 || raw_mag1027 == 3 || raw_min1027 == 3 ||
           raw_mip1027 == 3 || point_aniso1027 || mipnearest_aniso1027) &&
          f1027_named.fetch_add(1, std::memory_order_relaxed) < 16) {
        u32 w1027 = 0, h1027 = 0, d1027 = 0;
        fetch.Size(w1027, h1027, d1027);
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[filt1027] named fmt %u %ux%ux%u raw filt %u/%u/%u "
                      "raw-aniso %u eff-aniso %u maxLOD %.1f gen %u linear %d",
                      u32(fetch.Format()), w1027, h1027, d1027, raw_mag1027,
                      raw_min1027, raw_mip1027, raw_aniso1027,
                      desc.maxAnisotropy, double(desc.maxLOD), gen_levels,
                      linear1020 ? 1 : 0);
        TW2_PortLog(line);
      }
      if (n1020 == 1 || n1020 == 100 || n1020 == 1000 || n1020 == 10000 ||
          n1020 % 100000 == 0) {
        auto load1027 = [](const std::atomic<unsigned long long> &a) {
          return (unsigned long long)a.load(std::memory_order_relaxed);
        };
        char line[448];
        std::snprintf(line, sizeof(line),
                      "[filt1027] states %llu raw-aniso %llu/%llu/%llu/%llu/"
                      "%llu/%llu/%llu/%llu filt3 mag %llu min %llu mip %llu "
                      "aniso67-linear-chain %llu point-aniso-chain %llu "
                      "mipnearest-aniso-chain %llu "
                      "(raw filter census, log-only)",
                      n1020, load1027(f1027_aniso[0]),
                      load1027(f1027_aniso[1]), load1027(f1027_aniso[2]),
                      load1027(f1027_aniso[3]), load1027(f1027_aniso[4]),
                      load1027(f1027_aniso[5]), load1027(f1027_aniso[6]),
                      load1027(f1027_aniso[7]), load1027(f1027_mag3),
                      load1027(f1027_min3), load1027(f1027_mip3),
                      load1027(f1027_aniso67_chain),
                      load1027(f1027_point_aniso),
                      load1027(f1027_mipnearest_aniso));
        TW2_PortLog(line);
      }
    }
    // work1034d checker/haze census (log-only, no behaviour change,
    // no flag): the last fetch-constant fields with no reader in
    // this tree and no population in any held log (field table:
    // rexglue texture_fetch_field.h / texture_layout.h comment).
    // (1) Number mode, dword 3 bit 0: 1 = integer results (console
    // returns the stored code, e.g. 0..255 for 8-bit channels)
    // where the host UNORM/BC sample always returns the fraction;
    // no bit in the texture index word carries it (exp-adjust /
    // stacked / scale / DRS only), so an integer-mode bind reads
    // ~255x too small here. (2) Border size, dword 3 bit 31
    // (fetch.Border()): only a census2 log line reads it; Size()
    // counts the border texels and upload/sampling treat the
    // whole surface as the image, so a bordered texture samples
    // shifted/scaled by the border ring. (3) Volume mag/min
    // filter, dword 4 bits 0/1: stacked binds pass only their OR
    // (kStackedLayerLinearBit, draw.cpp) and true Tex3D binds pass
    // nothing -- the Vulkan sampler's mag/min filter governs the
    // W axis too, so a volume filter differing from mag/min (or
    // vol-mag != vol-min on stacked) blends layers the console
    // point-samples, or vice versa. (4) Spare bits no field table
    // names (dword 0 bits 19-21, dword 1 bits 8/9/11, dword 3
    // bits 28-30, dword 4 bits 10/11/21, dword 5 bits 3-8): any
    // population there is a field this port silently drops.
    // Same states-not-binds denominator as sampler1020 (memo words
    // carry dwords 0/3/4/5 whole, so each distinct cell reaches
    // construction; pair with checker1013 bind weight). Kill
    // gates in the work1034d report; nothing is flipped blind.
    {
      const bool num1034 = (fetch.dword[3] & 1u) != 0;
      const bool border1034 = fetch.Border();
      const bool border_axis1034 =
          u32(fetch.Address(0)) >= 4u || u32(fetch.Address(1)) >= 4u ||
          u32(fetch.Address(2)) >= 4u;
      const bool vol_dim1034 =
          fetch.Dimension() == TextureDimension::Tex3D || fetch.Stacked();
      const bool vol_mag1034 =
          fetch.VolumeMagFilter() != TextureFilter::Point;
      const bool vol_min1034 =
          fetch.VolumeMinFilter() != TextureFilter::Point;
      const bool vol_mismatch1034 =
          vol_dim1034 &&
          (vol_mag1034 != (fetch.MagFilter() != TextureFilter::Point) ||
           vol_min1034 != (fetch.MinFilter() != TextureFilter::Point));
      const bool vol_split1034 = vol_dim1034 && vol_mag1034 != vol_min1034;
      const uint32_t spare1034 =
          ((fetch.dword[0] >> 19) & 7u) | (((fetch.dword[1] >> 8) & 3u) << 3) |
          (((fetch.dword[1] >> 11) & 1u) << 5) |
          (((fetch.dword[3] >> 28) & 7u) << 6) |
          (((fetch.dword[4] >> 10) & 3u) << 9) |
          (((fetch.dword[4] >> 21) & 1u) << 11) |
          (((fetch.dword[5] >> 3) & 0x3Fu) << 12);
      static std::atomic<unsigned long long> x1034_num{0}, x1034_border{0},
          x1034_border_axis{0}, x1034_vol_dim{0}, x1034_vol_mismatch{0},
          x1034_vol_split{0}, x1034_spare{0}, x1034_named{0};
      if (num1034)
        x1034_num.fetch_add(1, std::memory_order_relaxed);
      if (border1034)
        x1034_border.fetch_add(1, std::memory_order_relaxed);
      if (border1034 && border_axis1034)
        x1034_border_axis.fetch_add(1, std::memory_order_relaxed);
      if (vol_dim1034)
        x1034_vol_dim.fetch_add(1, std::memory_order_relaxed);
      if (vol_mismatch1034)
        x1034_vol_mismatch.fetch_add(1, std::memory_order_relaxed);
      if (vol_split1034)
        x1034_vol_split.fetch_add(1, std::memory_order_relaxed);
      if (spare1034)
        x1034_spare.fetch_add(1, std::memory_order_relaxed);
      if ((num1034 || border1034 || vol_mismatch1034 || vol_split1034 ||
           spare1034) &&
          x1034_named.fetch_add(1, std::memory_order_relaxed) < 16) {
        u32 w1034 = 0, h1034 = 0, d1034 = 0;
        fetch.Size(w1034, h1034, d1034);
        char line[384];
        std::snprintf(line, sizeof(line),
                      "[fetch1034] named fmt %u %ux%ux%u dim %u stacked %d "
                      "num %d border %d addr %u/%u/%u vol %d/%d filt %u/%u/%u "
                      "spare %05X maxLOD %.1f gen %u",
                      u32(fetch.Format()), w1034, h1034, d1034,
                      u32(fetch.Dimension()), fetch.Stacked() ? 1 : 0,
                      num1034 ? 1 : 0, border1034 ? 1 : 0,
                      u32(fetch.Address(0)), u32(fetch.Address(1)),
                      u32(fetch.Address(2)), vol_mag1034 ? 1 : 0,
                      vol_min1034 ? 1 : 0, u32(fetch.MagFilter()),
                      u32(fetch.MinFilter()), u32(fetch.MipFilter()),
                      spare1034, double(desc.maxLOD), gen_levels);
        TW2_PortLog(line);
      }
      if (n1020 == 1 || n1020 == 100 || n1020 == 1000 || n1020 == 10000 ||
          n1020 % 100000 == 0) {
        auto load1034 = [](const std::atomic<unsigned long long> &a) {
          return (unsigned long long)a.load(std::memory_order_relaxed);
        };
        char line[448];
        std::snprintf(line, sizeof(line),
                      "[fetch1034] states %llu num-mode %llu border-size %llu "
                      "border-axis %llu vol-dim %llu vol-mismatch %llu "
                      "vol-split %llu spare-bits %llu "
                      "(unread fetch-field census, log-only)",
                      n1020, load1034(x1034_num), load1034(x1034_border),
                      load1034(x1034_border_axis), load1034(x1034_vol_dim),
                      load1034(x1034_vol_mismatch), load1034(x1034_vol_split),
                      load1034(x1034_spare));
        TW2_PortLog(line);
      }
    }
    if (n1020 == 1 || n1020 == 100 || n1020 == 1000 || n1020 == 10000 ||
        n1020 % 100000 == 0) {
      auto load1020 = [](const std::atomic<unsigned long long> &a) {
        return (unsigned long long)a.load(std::memory_order_relaxed);
      };
      char line[448];
      std::snprintf(line, sizeof(line),
                    "[sampler1020] states %llu chain-maxlod %llu lod0-linear %llu "
                    "lod0-gen %llu mip-nearest %llu aniso 1 %llu 2-4 %llu 8 %llu "
                    "16 %llu aniso1-chain %llu bias neg %llu le-1 %llu pos %llu "
                    "minlod-pos %llu lodscale %llu table-full %llu "
                    "(effective sampler census, log-only)",
                    n1020, load1020(s1020_chain), load1020(s1020_lod0_linear),
                    load1020(s1020_lod0_gen), load1020(s1020_mip_nearest),
                    load1020(s1020_aniso1), load1020(s1020_aniso24),
                    load1020(s1020_aniso8), load1020(s1020_aniso16),
                    load1020(s1020_aniso1_chain), load1020(s1020_bias_neg),
                    load1020(s1020_bias_le_m1), load1020(s1020_bias_pos),
                    load1020(s1020_minlod), load1020(s1020_lodscale),
                    (unsigned long long)g_sampler_table_full.load(
                        std::memory_order_relaxed));
      TW2_PortLog(line);
    }
  }

  uint64_t key = uint64_t(desc.addressU) | uint64_t(desc.addressV) << 4 |
                 uint64_t(desc.addressW) << 8 | uint64_t(desc.magFilter) << 12 |
                 uint64_t(desc.minFilter) << 14 | uint64_t(desc.mipmapMode) << 16 |
                 uint64_t(desc.maxAnisotropy) << 18 |
                 // Build 626 F5: the effective (clamped) LOD range, not the
                 // raw fetch levels, or sizes sharing fetch words collide.
                 uint64_t(std::min(uint32_t(desc.minLOD), 15u)) << 24 |
                 uint64_t(std::min(uint32_t(desc.maxLOD), 15u)) << 28 |
                 uint64_t(fetch.MipFilter()) << 32 |
                 uint64_t(uint32_t(fetch.LodBias()) & 0x3FF) << 34 | uint64_t(desc.borderColor) << 44 |
                 uint64_t(lod_scale.code) << 48 |
                 uint64_t(bias_plus_applied ? 1u : 0u) << 52;
  auto it = g_samplers.find(key);
  if (it != g_samplers.end())
    return it->second;

  auto &s = State();
  uint32_t slot = UINT32_MAX;
  for (uint32_t i = kFirstDynamicSamplerSlot; i < kSamplerDescriptorCount; ++i) {
    if (!s.sampler_slot_used[i]) {
      slot = i;
      break;
    }
  }
  if (slot == UINT32_MAX) {
    // Batch 10 (audit M S2): was an RGPU_WARN once, which never reaches the
    // digest, so a silent wrong-filtering fallback was invisible in the test
    // log. Capped port log + counter in the memory report; behaviour (the
    // linear-clamp fallback itself) is unchanged. No LRU eviction yet --
    // that is a behaviour change to price from this counter first.
    const uint64_t total = g_sampler_table_full.fetch_add(1, std::memory_order_relaxed) + 1;
    if (total <= 8 || total % 256 == 0) {
      char line[220];
      std::snprintf(line, sizeof(line),
                    "sampler table full: distinct sampler state %llu fell back to linear clamp "
                    "(%u dynamic slots; wrong filtering, not black; sampler-full counter in memory report)",
                    static_cast<unsigned long long>(total),
                    unsigned(kSamplerDescriptorCount - kFirstDynamicSamplerSlot));
      TW2_PortLog(line);
    }
    return kLinearClampSamplerSlot;
  }
  auto sampler = s.device->createSampler(desc);
  if (!sampler) {
    // tw2de (2026-12-23, batch 5a G6): the fallback was silent and the memo cached
    // it; name the descriptor that failed (capped).
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
      char line[260];
      std::snprintf(line, sizeof(line),
                    "sampler creation FAILED, linear-clamp fallback: addr %u/%u/%u filters %u/%u mip %u "
                    "aniso %u LOD %.2f..%.2f bias %.2f border %u",
                    u32(desc.addressU), u32(desc.addressV), u32(desc.addressW), u32(desc.magFilter),
                    u32(desc.minFilter), u32(desc.mipmapMode), desc.maxAnisotropy, double(desc.minLOD),
                    double(desc.maxLOD), double(desc.mipLODBias), u32(desc.borderColor));
      TW2_PortLog(line);
    }
    return kLinearClampSamplerSlot;
  }
  s.sampler_slot_used[slot] = true;
  WriteSamplerSlot(s, slot, sampler.get());
  g_sampler_objects.push_back(std::move(sampler));
  g_samplers.emplace(key, slot);
  return slot;
}

} // namespace

// tw2de (2026-12-18): for FrontBufferWrittenLocked. See textures.h.
uint64_t TextureWrittenFrame(const HostTexture *texture) { return texture != nullptr ? texture->written_frame : 0; }

uint64_t TextureFrameNumber() { return g_frame; }

} // namespace renut::gpu
