/**
 * @file    gpu/d3d/hooks/draw.cpp
 * @brief   Draw, clear and resolve entry points, and the shader setters.
 *
 * The draws replace N&B's D3D entirely: the originals would flush the device's
 * dirty state into GPU packets, including binding shaders by reading their
 * microcode, which renderer-owned shader objects do not carry. Clear, Resolve
 * and tiling queue their host work and do the device work of N&B's D3D
 * natively (d3d_native.h): dirty masks, the tiling state, fences on the
 * destination.
 *
 * The host work runs on the render thread (queued.h); a device recording a
 * command buffer records its draws, clears and resolves (command_buffers.h)
 * instead. Neither takes State().mutex here.
 */
extern "C" void TW2_PortLog(const char* msg);
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <rex/hook.h>
#include <rex/cvar.h>
#include <string>
#include <fmt/format.h>
REXCVAR_DECLARE(bool, tw2de_diag_log);  // tw2de (2026-11-10): textures.cpp
// tw2de (2026-12-20): the flag-file switch (src/tw2_graphics_selftest.cpp), for the movie-cover drop.
extern "C" bool TW2_FlagFilePresent(const char* name);

#include "renut_engine/gpu/render/draw.h"  // tw2de (2026-11-05): rtw ([rtwork])
#include "renut_engine/gpu/tw2de_renut_select.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"  // tw2de (2026-12-20): EmptyMovieTexture
#include <rex/types.h>

#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/d3d/d3d_native.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/backend/video.h"

using namespace renut::gpu;

// tw2de (2026-10-26, diagnostic: the profiling build's black screen, 0 draws on the render thread): what the game's
// draw, clear and resolve calls did at the hooks, for the heartbeat (d3d/hooks/device.cpp, log_diagnostics):
// [0] draws seen, [1] of them skipped (not Active: host_ready false or shutting down), [2] recorded into a command
// buffer, [3] clears and resolves seen, [4] of them skipped, [5] recorded.
std::atomic<uint64_t> g_tw2de_hook_counts[6];
// tw2de (2026-11-12, tw2de_diag_frames: the black frames): this frame's resolve destinations (the LAST 8, in
// chronological order; batch 3 E2 - the scan-out resolve is rarely among the first 8 in gameplay), for the
// Swap's per-frame line (device.cpp). Main thread only.
u32 g_tw2de_frame_resolve_dests[8];
// tw2de (2026-12-23, present fallback): the resolve flags beside each destination, so the Swap
// fallback can tell a colour resolve from a depth resolve ((flags & 7) == 4) instead of offering
// a depth surface as the picture. Same last-8 ring, same thread.
u32 g_tw2de_frame_resolve_flags[8];
u32 g_tw2de_frame_resolves = 0;
// tw2de (2026-12-21): the surface the Swap actually presented (its own front buffer, or the last resolve destination it
// fell back to), for the resolve probe: the probe paints the source of a resolve, and only the presented destination is
// what the screen shows. Main thread only, like the two above.
u32 g_tw2de_presented_va = 0;

// A float argument also takes the GPR (or stack) slot of its position, which
// the marshaling does not skip: the u32 after each double in the hooks'
// parameters stands in for it.

namespace {

constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
// D3DVIEWPORT9 {0, 0, 0xFFFF, 0xFFFF, 0.0, 1.0} in N&B's data (unk_820018DC):
// the whole surface.
constexpr u32 kFullViewport = 0x820018DC;
// D3DRS_HIZWRITEENABLE's index in the render state table.
constexpr u32 kRenderStateHiZWriteEnable = 97;

// Guest memory Begin*Vertices hands out; the game writes one draw's vertices
// into it before its next D3D call. One per device, as devices record on
// different threads.
constexpr u32 kVerticesScratchSize = 4u << 20;
std::mutex g_vertices_scratch_mutex;  // devices call from their own threads
std::unordered_map<u32, u32> g_vertices_scratch;

u32 VerticesScratch(u32 device) {
  std::lock_guard lock(g_vertices_scratch_mutex);
  u32 &scratch = g_vertices_scratch[device];
  if (!scratch)
    scratch = records::AllocPhysicalBlock(kVerticesScratchSize);
  return scratch;
}

bool Active() {
  auto &s = State();
  return s.host_ready && !s.shutting_down.load(std::memory_order_acquire);
}

// tw2de (2026-10-26): g_tw2de_hook_counts. kind 0: a draw, 3: a clear or a resolve.
void NoteHook(u32 device, int kind) {
  g_tw2de_hook_counts[kind].fetch_add(1, std::memory_order_relaxed);
  // tw2de (2026-12-14): the phone's "draws 0, clears 0" line is this same counter, so this line says whether the
  // hooks are entered at all. Six lines, then silent.
  static std::atomic<uint64_t> note_hook_seen{0};
  const uint64_t seen = note_hook_seen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (seen <= 6)
    RGPU_INFO("[tw2trace] NoteHook entered: device {:08X} kind {} (entry {}, counter now {})", device, kind, seen,
              g_tw2de_hook_counts[kind].load(std::memory_order_relaxed));
  if (!Active())
    g_tw2de_hook_counts[kind + 1].fetch_add(1, std::memory_order_relaxed);
  else if (IsRecordingCommandBuffer(device))
    g_tw2de_hook_counts[kind + 2].fetch_add(1, std::memory_order_relaxed);
}

void StoreU32(u32 va, u32 value) {
  if (auto *p = GuestPtr<be_u32>(va))
    *p = value;
}

u32 LoadU32(u32 va) {
  const auto *p = GuestPtr<const be_u32>(va);
  return p ? u32(*p) : 0;
}

// tw2de (2026-12-20): the movie's frame never reaches its texture, so its quad paints black over the whole frame.
//
// The 02:11 run settles where the black comes from: the movie texture's guest bytes are all zero at every bind (one
// hash, 14A97F29688BD283, 0 of 320 samples non-zero, the same at bind 0 and at bind 4800), the address is readable,
// and the movie player's own status takes CRI's "E09031001M: Decoder core error" path in the manager's tick
// (0x828AC510 tests player+0xc5c == 1). The game therefore draws a full-screen quad that samples nothing, and every
// draw behind it is covered.
//
// The movie's textures are the ones the game fetches with an exponent adjust: textures.cpp counts exactly those binds
// and every one in these runs is negative (586-1,676 per 10 s). So a quad drawn with such a texture bound is the
// cover, and dropping it lets the rest of the frame reach the screen. That reading was wrong (one movie draw a
// frame, not a cover over the game), so the drop is off unless tw2-drop-movie-cover.flag is there.
// tw2de (2026-12-20, 15:10): OFF unless the flag file is there. The drop was built on the belief that the movie was
// covering the game; the 14:06 run showed the opposite - one four-vertex movie draw a frame, dropped every frame - so
// every run since 27aa7b5 presented a frame with its only possible content removed. Both states stay testable without
// a build: a file named tw2-drop-movie-cover.flag beside default.xex or in /storage/emulated/0/Download turns the drop
// on for that run; without it the movie quad draws.
constexpr const char *kDropMovieCoverFlag = "tw2-drop-movie-cover.flag";
bool DropMovieCover() {
  static const bool on = TW2_FlagFilePresent(kDropMovieCoverFlag);
  // tw2de (2026-12-26): say once per session that the drop is armed. A run that never draws a quad the rule
  // matches would otherwise leave the flag looking untested, and this line is what proves it was read.
  static const bool announced = [&]() {
    if (on) {
      char line[240];
      std::snprintf(line, sizeof(line),
                    "movie cover drop: ON for this run (tw2-drop-movie-cover.flag present): 4- and 6-vertex draws "
                    "that bind the movie texture are not drawn");
      TW2_PortLog(line);
    }
    return true;
  }();
  (void)announced;
  return on;
}
std::atomic<uint64_t> g_tw2de_movie_cover_dropped{0};

// The draw that samples the movie's empty frame texture, and nothing else.
//
// The first version of this asked for "a four-vertex draw whose texture carries an exponent adjust". The 04:57 run
// dropped 24,000 draws over 4,801 presents - five a frame - so that rule took four quads a frame that are not the
// movie with it. The bind path knows the exact texture (it hashes the guest bytes and finds them all zero), so this
// asks for that texture's address instead.
bool DrawIsMovieCover(u32 device, u32 vertex_count) {
  if (!DropMovieCover() || (vertex_count != 4 && vertex_count != 6))
    return false;
  // tw2de (2026-12-26): the empty texture is the movie's texture only while its bytes are all zero. A run whose
  // picture surface holds a real frame (320 of 320 sampled bytes non-zero) has EmptyMovieTexture() == 0, so the
  // test above could never fire there. The bind path also remembers every address the movie's data has resolved
  // to; a quad that binds one of those is the cover whether the frame in it is empty or stale.
  u32 movie_vas[8] = {};
  const int movie_va_count = tw2de::renut_gpu::MovieTextureVas(movie_vas, 8);
  const u32 empty_movie = tw2de::renut_gpu::EmptyMovieTexture();
  if (empty_movie == 0 && movie_va_count == 0)
    return false;
  for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
    const u32 va = LoadU32(device + d3d::kDeviceOffsetTextures + r * 4);
    if (va == 0)
      continue;
    if (empty_movie != 0 && va == empty_movie)
      return true;
    for (int m = 0; m < movie_va_count; ++m) {
      if (va == movie_vas[m])
        return true;
    }
  }
  return false;
}

// tw2de (2026-12-20): which textures the movie's quad binds. The upload puts the picture in the texture the bind of
// 43505500 resolves to; if the draw binds another address, that is why the screen is black.
void NoteMovieDrawTextures(u32 device, u32 vertex_count, bool indexed = false) {
  const u32 movie = tw2de::renut_gpu::EmptyMovieTexture();
  u32 movie_vas[8] = {};
  const int movie_va_count = tw2de::renut_gpu::MovieTextureVas(movie_vas, 8);
  bool binds_movie = false;
  for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
    const u32 va = LoadU32(device + d3d::kDeviceOffsetTextures + r * 4);
    if (va == 0)
      continue;
    if (movie != 0 && va == movie) {
      binds_movie = true;
      break;
    }
    for (int m = 0; m < movie_va_count; ++m) {
      if (va == movie_vas[m]) {
        binds_movie = true;
        break;
      }
    }
    if (binds_movie)
      break;
  }
  // tw2de (2026-12-22): every draw that binds the movie's texture, whatever its vertex count.
  //
  // The 57277d9 run printed no "movie draw" line at all, and this probe only looked at four- and six-vertex draws. So
  // the movie is not drawn as a quad on this image: it is drawn as some other primitive, or not drawn at all, and the
  // texture the hand-off fills is bound but never used to paint the frame. That is why the decoded picture reaches
  // guest memory (the bind path hashes 320 non-zero bytes of it) and the frame on screen still lacks it. These two
  // counts name which: the first twelve such draws in full, then one line a second with the totals.
  static std::atomic<uint64_t> s_movie_draws{0}, s_draws{0};
  static std::atomic<int64_t> s_next_ms{0};
  s_draws.fetch_add(1, std::memory_order_relaxed);
  if (binds_movie) {
    const uint64_t bound = s_movie_draws.fetch_add(1, std::memory_order_relaxed) + 1;
    if (bound <= 12) {
      char first_line[200];
      std::snprintf(first_line, sizeof(first_line),
                    "movie draw: %s %u vertices binds the movie texture %08X (op %llu)", indexed ? "indexed" : "plain",
                    vertex_count, movie, static_cast<unsigned long long>(tw2de::renut_gpu::NoteMovieOrder()));
      TW2_PortLog(first_line);
    }
  }
  {
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    int64_t next = s_next_ms.load(std::memory_order_relaxed);
    if (now >= next && s_next_ms.compare_exchange_strong(next, now + 5000, std::memory_order_relaxed)) {  // perf: 5 s, was 1 s
      char tally[220];
      std::snprintf(tally, sizeof(tally),
                    "movie draws 1s: %llu of %llu draws bind the movie texture (%08X, %d objects known)",
                    static_cast<unsigned long long>(s_movie_draws.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(s_draws.load(std::memory_order_relaxed)), movie, movie_va_count);
      TW2_PortLog(tally);
    }
  }
  if (vertex_count != 4 && vertex_count != 6)
    return;
  static std::atomic<unsigned> said{0};
  const unsigned n = said.fetch_add(1, std::memory_order_relaxed);
  if (n >= 8 && n % 600 != 0)
    return;
  char line[240];
  int used = std::snprintf(line, sizeof(line), "movie quad: %u vertices binds", vertex_count);
  if (used < 0)
    return;
  for (u32 r = 0; r < d3d::kTextureFetchSlots && size_t(used) + 12 < sizeof(line); ++r) {
    const u32 va = LoadU32(device + d3d::kDeviceOffsetTextures + r * 4);
    if (va == 0)
      continue;
    const int wrote = std::snprintf(line + used, sizeof(line) - size_t(used), " %08X", va);
    if (wrote <= 0)
      break;
    used += wrote;
  }
  std::snprintf(line + used, sizeof(line) - size_t(used), " (movie texture %08X%s, op %llu)",
                tw2de::renut_gpu::EmptyMovieTexture(), binds_movie ? ", bound" : "",
                static_cast<unsigned long long>(tw2de::renut_gpu::NoteMovieOrder()));
  TW2_PortLog(line);
}

void NoteMovieCoverDropped(u32 vertex_count) {
  const uint64_t n = g_tw2de_movie_cover_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n == 1 || n % 600 == 0) {
    char line[200];
    std::snprintf(line, sizeof(line),
                  "movie cover dropped: %llu draws so far (a %u-vertex draw whose texture carries the movie's "
                  "exponent adjust)",
                  static_cast<unsigned long long>(n), vertex_count);
    TW2_PortLog(line);
  }
}

bool ReadRect(u32 va, ClearRect &rect) {
  const auto *p = GuestPtr<const be_u32>(va);
  if (!p)
    return false;
  rect = {i32(u32(p[0])), i32(u32(p[1])), i32(u32(p[2])), i32(u32(p[3]))};
  return true;
}

bool ReadVector4(u32 va, float out[4]) {
  const auto *p = GuestPtr<const be_u32>(va);
  if (!p)
    return false;
  for (int i = 0; i < 4; ++i) {
    const u32 bits = p[i];
    std::memcpy(&out[i], &bits, 4);
  }
  return true;
}

// tw2de (2026-12-22): what the draws actually are, because the menu frame carries the background and nothing else.
//
// He reported the frame itself empty on the frames where the theme shows - no logo, no buttons, no text - so the UI
// draws either never reach the device, or are recorded into something that is not the frame. One line a second says
// how many draws there were, how their sizes fall, whether they were recorded or queued, and what the last one had
// bound; the first sixteen UI-sized draws are printed in full with their render target, shaders and textures.
void NoteDrawTally(u32 device, u32 count, bool indexed, bool recorded, bool dropped) {
  static std::atomic<uint64_t> s_total{0}, s_indexed{0}, s_recorded{0}, s_dropped{0}, s_notex{0};
  static std::atomic<uint64_t> s_size[8];
  static std::atomic<uint32_t> s_rt{0}, s_ps{0}, s_vs{0}, s_depth{0};
  static std::atomic<int64_t> s_next_ms{0};
  static std::atomic<unsigned> s_named{0};

  const u32 rt = LoadU32(device + d3d::kDeviceOffsetRenderTargets);
  const u32 depth = LoadU32(device + d3d::kDeviceOffsetDepthStencil);
  const u32 ps = LoadU32(device + d3d::kDeviceOffsetPixelShader);
  const u32 vs = LoadU32(device + d3d::kDeviceOffsetVertexShader);
  u32 textures[4] = {};
  u32 texture_slots[4] = {};
  int bound = 0;
  for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
    const u32 va = LoadU32(device + d3d::kDeviceOffsetTextures + r * 4);
    if (va == 0)
      continue;
    if (bound < 4) {
      textures[bound] = va;
      texture_slots[bound] = r;
    }
    ++bound;
  }
  s_total.fetch_add(1, std::memory_order_relaxed);
  if (indexed) s_indexed.fetch_add(1, std::memory_order_relaxed);
  if (recorded) s_recorded.fetch_add(1, std::memory_order_relaxed);
  if (dropped) s_dropped.fetch_add(1, std::memory_order_relaxed);
  if (bound == 0) s_notex.fetch_add(1, std::memory_order_relaxed);
  const int bucket = count <= 4 ? 0 : count <= 6 ? 1 : count <= 12 ? 2 : count <= 32 ? 3
                     : count <= 128 ? 4 : count <= 256 ? 5 : count <= 1024 ? 6 : 7;
  s_size[bucket].fetch_add(1, std::memory_order_relaxed);
  s_rt.store(rt, std::memory_order_relaxed);
  s_ps.store(ps, std::memory_order_relaxed);
  s_vs.store(vs, std::memory_order_relaxed);
  s_depth.store(depth, std::memory_order_relaxed);

  // The UI's own draws: not the huge background batches, not the one-texel clears.
  if (!dropped && count >= 8 && count <= 300 && s_named.fetch_add(1, std::memory_order_relaxed) < 16) {
    char line[320];
    std::snprintf(line, sizeof(line),
                  "draw detail: %u %s %s, rt %08X depth %08X, ps %08X vs %08X, %d textures "
                  "s%u:%08X s%u:%08X s%u:%08X s%u:%08X",
                  count, indexed ? "indices" : "vertices", recorded ? "recorded" : "queued", rt, depth, ps, vs,
                  bound, texture_slots[0], textures[0], texture_slots[1], textures[1], texture_slots[2],
                  textures[2], texture_slots[3], textures[3]);
    TW2_PortLog(line);
    // tw2de (2026-12-22): and whether the picture each of them samples has ever been written. A UI atlas that was
    // never resolved into and never uploaded samples as nothing, which under alpha blending is a menu with no buttons.
    for (int i = 0; i < bound && i < 4; ++i) {
      tw2de::renut_gpu::TextureBoundFacts facts;
      if (!tw2de::renut_gpu::TextureBoundFactsFor(textures[i], &facts))
        continue;
      char tex_line[260];
      std::snprintf(tex_line, sizeof(tex_line),
                    "draw texture: %08X data %08X, %u of %u sampled bytes non-zero, resolves %llu, written frame %llu, "
                    "uploaded %s, gpu written %s",
                    facts.va, facts.data, facts.nonzero, facts.samples,
                    static_cast<unsigned long long>(facts.resolves),
                    static_cast<unsigned long long>(facts.written_frame), facts.uploaded ? "yes" : "no",
                    facts.gpu_written ? "yes" : "no");
      TW2_PortLog(tex_line);
    }
  }

  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t next = s_next_ms.load(std::memory_order_relaxed);
  if (now < next || !s_next_ms.compare_exchange_strong(next, now + 5000, std::memory_order_relaxed))  // perf: 5 s, was 1 s
    return;
  char line[400];
  std::snprintf(line, sizeof(line),
                "draws 1s: %llu total (%llu indexed, %llu recorded, %llu dropped, %llu with no texture) | sizes "
                "<=4:%llu <=6:%llu <=12:%llu <=32:%llu <=128:%llu <=256:%llu <=1024:%llu >1024:%llu | last rt %08X "
                "depth %08X ps %08X vs %08X",
                static_cast<unsigned long long>(s_total.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_indexed.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_recorded.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_dropped.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_notex.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[0].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[1].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[2].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[3].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[4].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[5].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[6].load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_size[7].load(std::memory_order_relaxed)),
                s_rt.load(std::memory_order_relaxed), s_depth.load(std::memory_order_relaxed),
                s_ps.load(std::memory_order_relaxed), s_vs.load(std::memory_order_relaxed));
  TW2_PortLog(line);
  // tw2de (2026-12-22): the state the last draw was rasterised with. Blend control 0x00010001 is ONE/ZERO/ADD, which
  // Xenos treats as no blending; a colour write mask of 0 writes nothing at all whatever the shader outputs.
  {
    uint32_t blend = 0, mask = 0, depth = 0, colors = 0;
    tw2de::renut_gpu::DrawStateSnapshot(&blend, &mask, &depth, &colors);
    char state[220];
    std::snprintf(state, sizeof(state),
                  "draw state 1s: blend %08X colour_mask %04X depth %08X colour_targets %u (%s)", blend, mask, depth,
                  colors, mask == 0 ? "NOTHING CAN BE WRITTEN: the colour write mask is 0" : "colour writes allowed");
    TW2_PortLog(state);
  }
  // tw2de (2026-12-22): the vertex streams behind the draws. A stream the guest never declared, or one whose count
  // came back 0, is uploaded as zeros and puts every vertex at the origin: nothing on screen, counters climbing.
  {
    uint32_t filled = 0, unfilled = 0, count = 0, stride = 0, guest = 0, host = 0;
    bool has_data = false;
    tw2de::renut_gpu::StreamFillSnapshot(&filled, &unfilled, &has_data, &count, &stride, &guest, &host);
    char streams[240];
    std::snprintf(streams, sizeof(streams),
                  "streams 1s: %u filled, %u unfilled | last: data %s, %u vertices, guest stride %u, guest declares "
                  "%u, host stride %u%s",
                  filled, unfilled, has_data ? "yes" : "NO", count, stride, guest, host,
                  unfilled && !filled ? " - every stream is zeros: every vertex at the origin" : "");
    TW2_PortLog(streams);
  }
}

// void D3DDevice_DrawVertices(D3DDevice*, D3DPRIMITIVETYPE, UINT StartVertex,
//                             UINT VertexCount) [0x8222C7A0]
void D3DDevice_DrawVertices_hook(u32 device, u32 primitive, u32 start_vertex, u32 vertex_count) {
  // tw2de (2026-12-10, Android port): same unconditional proof as Swap, on the draw side: before any branch, no cvar.
  {
    static std::atomic<uint32_t> tw2_trace{0};
    const uint32_t n = tw2_trace.fetch_add(1, std::memory_order_relaxed);
    if (n < 10) RGPU_INFO("[tw2trace] D3DDevice_DrawVertices reached the hook (call {}, {} vertices)", n + 1, vertex_count);
  }
  NoteHook(device, 0);  // tw2de (2026-10-26, diagnostic)
  if (!Active())
    return;
  NoteMovieDrawTextures(device, vertex_count);
  if (DrawIsMovieCover(device, vertex_count)) {
    NoteMovieCoverDropped(vertex_count);
    NoteDrawTally(device, vertex_count, false, IsRecordingCommandBuffer(device), true);
    return;
  }
  NoteDrawTally(device, vertex_count, false, IsRecordingCommandBuffer(device), false);
  tw2de::renut_gpu::NoteFrameOp('D', primitive, vertex_count);
  DrawCall call;
  call.primitive = primitive;
  call.start_vertex = start_vertex;
  call.count = vertex_count;
  if (IsRecordingCommandBuffer(device))
    RecordDraw(device, call, 0, 0);
  else
    QueueDraw(device, call, 0, 0);
}

// void D3DDevice_DrawIndexedVertices(D3DDevice*, D3DPRIMITIVETYPE, INT BaseVertexIndex,
//                                    UINT StartIndex, UINT IndexCount) [0x826567C8]
void D3DDevice_DrawIndexedVertices_hook(u32 device, u32 primitive, u32 base_vertex,
                                        u32 start_index, u32 index_count) {
  NoteHook(device, 0);  // tw2de (2026-10-26, diagnostic)
  if (!Active())
    return;
  // tw2de (2026-12-22): the movie's draw may be indexed. The 57277d9 run's menu is drawn as indexed batches (30, 96,
  // 552, 642 indices), so a probe on the plain path alone cannot say whether the movie is drawn or not.
  NoteMovieDrawTextures(device, index_count, true);
  if (DrawIsMovieCover(device, index_count)) {
    NoteMovieCoverDropped(index_count);
    NoteDrawTally(device, index_count, true, IsRecordingCommandBuffer(device), true);
    return;
  }
  NoteDrawTally(device, index_count, true, IsRecordingCommandBuffer(device), false);
  tw2de::renut_gpu::NoteFrameOp('D', primitive, index_count);
  DrawCall call;
  call.primitive = primitive;
  call.indexed = true;
  call.base_vertex = i32(base_vertex);
  call.start_index = start_index;
  call.count = index_count;
  if (IsRecordingCommandBuffer(device))
    RecordDraw(device, call, 0, 0);
  else
    QueueDraw(device, call, 0, 0);
}

// void D3DDevice_DrawIndexedTessellatedVertices(D3DDevice*, D3DTESSPRIMITIVETYPE,
//     INT BaseVertexIndex, UINT StartIndex, UINT IndexCount) [0x82230838]
// Replaced like the other draws: the original's state flush binds the shader
// from its microcode, and bugchecks (0xF5) on a tessellation shader without
// the tessellation state the original SetVertexShader keeps. The draw is
// tessellated on the host (DrawCall::tessellation).
void D3DDevice_DrawIndexedTessellatedVertices_hook(u32 device, u32 primitive, u32 base_vertex,
                                                   u32 start_index, u32 index_count) {
  if (!Active())
    return;
  DrawCall call;
  call.primitive = primitive;
  call.tessellation = true;
  call.indexed = true;
  call.base_vertex = i32(base_vertex);
  call.start_index = start_index;
  call.count = index_count;
  if (IsRecordingCommandBuffer(device))
    RecordDraw(device, call, 0, 0);
  else
    QueueDraw(device, call, 0, 0);
}

// void D3DDevice_DrawVerticesUP(D3DDevice*, D3DPRIMITIVETYPE, UINT VertexCount,
//                               const void *pVertexStreamZeroData, UINT Stride) [0x8222E520]
void D3DDevice_DrawVerticesUP_hook(u32 device, u32 primitive, u32 vertex_count, u32 data,
                                   u32 stride) {
  NoteHook(device, 0);  // tw2de (2026-10-26, diagnostic)
  if (!Active() || !data)
    return;
  // tw2de (2026-12-22): the game draws through these two hooks, not the vertex-buffer ones: the cfcc677 run printed
  // "frame ops" (which all four call) and not one "draws 1s" or "draw detail" line, which is what a probe on the
  // other two paths looks like from a log.
  NoteMovieDrawTextures(device, vertex_count);
  if (DrawIsMovieCover(device, vertex_count)) {
    NoteMovieCoverDropped(vertex_count);
    NoteDrawTally(device, vertex_count, false, IsRecordingCommandBuffer(device), true);
    return;
  }
  NoteDrawTally(device, vertex_count, false, IsRecordingCommandBuffer(device), false);
  tw2de::renut_gpu::NoteFrameOp('D', primitive, vertex_count);
  DrawCall call;
  call.primitive = primitive;
  call.count = vertex_count;
  call.up_vertices = GuestPtr<const u8>(data);
  call.up_stride = stride;
  call.up_vertex_count = vertex_count;
  if (IsRecordingCommandBuffer(device))
    RecordDraw(device, call, vertex_count * stride, 0);
  else
    QueueDraw(device, call, vertex_count * stride, 0);
}

// void D3DDevice_DrawIndexedVerticesUP(D3DDevice*, D3DPRIMITIVETYPE, UINT MinVertexIndex,
//     UINT NumVertices, UINT IndexCount, const void *pIndexData, D3DFORMAT IndexDataFormat,
//     const void *pVertexStreamZeroData, UINT VertexStreamZeroStride) [0x82656728]
void D3DDevice_DrawIndexedVerticesUP_hook(u32 device, u32 primitive, u32 min_vertex,
                                          u32 num_vertices, u32 index_count, u32 index_data,
                                          u32 index_format, u32 vertex_data, u32 stride) {
  NoteHook(device, 0);  // tw2de (2026-10-26, diagnostic)
  if (!Active() || !index_data || !vertex_data)
    return;
  NoteMovieDrawTextures(device, index_count, true);
  if (DrawIsMovieCover(device, index_count)) {
    NoteMovieCoverDropped(index_count);
    NoteDrawTally(device, index_count, true, IsRecordingCommandBuffer(device), true);
    return;
  }
  NoteDrawTally(device, index_count, true, IsRecordingCommandBuffer(device), false);
  tw2de::renut_gpu::NoteFrameOp('D', primitive, index_count);
  DrawCall call;
  call.primitive = primitive;
  call.indexed = true;
  call.count = index_count;
  call.up_indices = GuestPtr<const u8>(index_data);
  call.up_indices_32 = (index_format & 4) != 0;  // D3DFMT_INDEX32
  call.up_vertices = GuestPtr<const u8>(vertex_data);
  call.up_stride = stride;
  call.up_vertex_count = min_vertex + num_vertices;
  const u32 vertex_bytes = call.up_vertex_count * stride;
  const u32 index_bytes = index_count * (call.up_indices_32 ? 4 : 2);
  if (IsRecordingCommandBuffer(device))
    RecordDraw(device, call, vertex_bytes, index_bytes);
  else
    QueueDraw(device, call, vertex_bytes, index_bytes);
}

// void *D3DDevice_BeginVertices(D3DDevice*, D3DPRIMITIVETYPE, UINT VertexCount,
//                               UINT VertexStreamZeroStride) [0x8222CC50]
// Callers write the vertices, then end inline by restoring m_pRing from the
// device, so the draw's state is captured now and its vertices copied at the
// device's next hook (FlushDeferredVertices).
u32 D3DDevice_BeginVertices_hook(u32 device, u32 primitive, u32 vertex_count, u32 stride) {
  NoteHook(device, 0);  // tw2de (2026-10-26, diagnostic)
  const u64 bytes = u64(vertex_count) * stride;
  if (!bytes || bytes > kVerticesScratchSize)
    return 0;
  // The inline end: m_pRing = [device + kDeviceOffsetVerticesRingEnd].
  StoreU32(device + d3d::kDeviceOffsetVerticesRingEnd,
           LoadU32(device + u32(offsetof(d3d::Device, m_pRing))));

  const u32 scratch = VerticesScratch(device);
  if (!scratch)
    return 0;
  // tw2de (2026-12-20): a movie cover drawn through Begin/End is the same cover: the game still writes its vertices
  // into the scratch, and the draw is simply never recorded. Nothing else about the call changes.
  if (DrawIsMovieCover(device, vertex_count)) {
    NoteMovieCoverDropped(vertex_count);
    return scratch;
  }
  DrawCall call;
  call.primitive = primitive;
  call.count = vertex_count;
  call.up_vertices = GuestPtr<const u8>(scratch);
  call.up_stride = stride;
  call.up_vertex_count = vertex_count;
  // Either way the device's previous Begin*Vertices data leaves the scratch
  // before the game writes this draw's over it.
  if (IsRecordingCommandBuffer(device))
    RecordDeferredDraw(device, call, call.up_vertices, u32(bytes));
  else if (Active())
    QueueDeferredDraw(device, call, call.up_vertices, u32(bytes));
  else
    FlushDeferredVertices(device);
  return scratch;
}

// A clear: the renderer's, recorded or queued, then N&B's device work.
// whole_target: BeginTiling's, of one tile's worth of EDRAM, which on the
// host is the whole tiled target.
void Clear(u32 device, u32 flags, const ClearRect *rect, const float color[4], float z,
           u32 stencil, bool whole_target) {
  NoteHook(device, 3);  // tw2de (2026-10-26, diagnostic)
  {
    // tw2de (2026-12-20): the frame's operation ring - a clear's flags and the colour it clears to.
    uint32_t rgba = 0;
    if (color != nullptr) {
      const auto byte = [](float v) { return uint32_t(v <= 0.0f ? 0.0f : (v >= 1.0f ? 255.0f : v * 255.0f)); };
      rgba = (byte(color[0]) << 24) | (byte(color[1]) << 16) | (byte(color[2]) << 8) | byte(color[3]);
    }
    tw2de::renut_gpu::NoteFrameOp('C', flags, rgba);
  }
  const ClearRect *host_rect = whole_target ? nullptr : rect;
  // tw2de (2026-12-16): say which branch a clear takes, because "clears 0" cannot tell a hook that never ran from one
  // that ran and dropped the work. The 03:42 log has D3DDevice_ClearF entered and accepted, and the counter still 0,
  // which leaves exactly two candidates: the device was not recording, and the renderer was not active, so the clear
  // went nowhere. This prints the decision for the first eight and every 600th after that.
  const bool recording = IsRecordingCommandBuffer(device);
  const bool active = recording ? false : Active();
  {
    static std::atomic<u64> logged{0};
    const u64 n = logged.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || n % 600 == 0) {
      RGPU_INFO("[clear] device {:08X} flags {:08X} whole {} rect {} recording {} active {} -> {}", device, flags,
                whole_target, rect != nullptr, recording, active,
                recording ? "recorded" : (active ? "queued" : "DROPPED: nothing is recording and the renderer is idle"));
      // tw2de (2026-12-18): the same decision through the port logger, which is the only one whose lines reach the
      // exported log. "clears 2856" in the overlay cannot say whether those clears were recorded, queued or dropped.
      {
        char line[200];
        std::snprintf(line, sizeof(line), "[clear] device %08X flags %08X whole %u rect %u recording %u active %u -> %s",
                      device, flags, whole_target ? 1u : 0u, rect != nullptr ? 1u : 0u, recording ? 1u : 0u,
                      active ? 1u : 0u,
                      recording ? "recorded" : (active ? "queued" : "DROPPED"));
        TW2_PortLog(line);
      }
    }
  }
  if (recording)
    RecordClear(device, flags, host_rect, color, z, stencil);
  else if (active)
    QueueClear(device, flags, host_rect, color, z, stencil);
  // tw2de: the device work is the game's own D3DDevice_ClearF, run by the hook.
}

// A resolve: the renderer's copy (and clear), then N&B's device work.
void Resolve(u32 device, u32 flags, const ClearRect *rect, u32 dest_texture, i32 dest_x,
             i32 dest_y, u32 dest_level, u32 dest_slice, u32 color_va, float clear_z,
             u32 clear_stencil, u32 parameters) {
  NoteHook(device, 3);  // tw2de (2026-10-26, diagnostic)
  // Batch 3 E2: keep the last 8 destinations, oldest first, so index min(count,8)-1 is always
  // the frame's most recent resolve. Bounded shift of at most 7 words per resolve.
  if (g_tw2de_frame_resolves < 8) {
    g_tw2de_frame_resolve_dests[g_tw2de_frame_resolves] = dest_texture;
    g_tw2de_frame_resolve_flags[g_tw2de_frame_resolves] = flags;
  } else {
    for (u32 i = 0; i < 7; ++i) {
      g_tw2de_frame_resolve_dests[i] = g_tw2de_frame_resolve_dests[i + 1];
      g_tw2de_frame_resolve_flags[i] = g_tw2de_frame_resolve_flags[i + 1];
    }
    g_tw2de_frame_resolve_dests[7] = dest_texture;
    g_tw2de_frame_resolve_flags[7] = flags;
  }
  ++g_tw2de_frame_resolves;
  float color[4] = {0, 0, 0, 0};
  const bool has_color = color_va && ReadVector4(color_va, color);
  // tw2de (2026-12-16): the same decision line as Clear, for the same reason.
  const bool recording = IsRecordingCommandBuffer(device);
  const bool active = recording ? false : Active();
  {
    static std::atomic<u64> logged{0};
    const u64 n = logged.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || n % 600 == 0) {
      RGPU_INFO("[resolve] device {:08X} flags {:08X} dest {:08X} recording {} active {} -> {}", device, flags,
                dest_texture, recording, active,
                recording ? "recorded" : (active ? "queued" : "DROPPED: nothing is recording and the renderer is idle"));
    }
  }
  if (recording) {
    RecordResolve(device, flags, rect, dest_texture, dest_x, dest_y, dest_level, dest_slice,
                  has_color ? color : nullptr, clear_z, clear_stencil);
  } else if (active) {
    QueueResolve(device, flags, rect, dest_texture, dest_x, dest_y, dest_level, dest_slice,
                 has_color ? color : nullptr, clear_z, clear_stencil);
  }
  // tw2de: the device work is the game's own D3DDevice_Resolve, run by the hook.
  // D3DRESOLVE_PARAMETERS { ColorFormat, ColorExpBias, DepthFormat }: the
  // flags already carry the exponent bias (D3DRESOLVE_EXPONENTBIAS, bits
  // 31:26; census F0000000 = -4 cancelling the HDR store +4), but capture
  // the struct once per distinct triple so a device log can confirm the
  // game passes the same bias here and no override is being dropped.
  if (parameters) {
    if (const auto *w = GuestPtr<const be_u32>(parameters)) {
      static std::atomic<u64> seen{0};
      const u64 key = (u64(u32(w[0])) << 32) | (u64(u32(w[1]) & 0xFFu) << 8) | (u32(w[2]) & 0xFFu);
      u64 prev = seen.load(std::memory_order_relaxed);
      if (prev != key && seen.compare_exchange_strong(prev, key, std::memory_order_relaxed)) {
        char line[160];
        std::snprintf(line, sizeof(line),
                      "[resolve-params] va %08X flags %08X ColorFormat %u ColorExpBias %d DepthFormat %u",
                      parameters, flags, u32(w[0]), int32_t(u32(w[1])), u32(w[2]));
        TW2_PortLog(line);
      }
    }
  }
}

// tw2de (2026-12-16): these four were declared and called at their N&B addresses, which are 0x1080 past the real
// entry in this image, so every one of them ran a fragment of the middle of another function: Resolve entered
// 0x510 bytes into sub_82D2C088 with registers it never set up, and the guest's divwu guard (twi 6,r11,0) trapped
// and killed the process. The hooks below were already moved to the real entries; the calls go there too now.
REX_EXTERN(__imp__sub_82D17C38);  // tw2de: the game's D3DDevice_ClearF (was 82D18CB8, 0x1080 high)
// tw2de (2026-11-10): FF XIII-2's D3DDevice_Resolve is 8286A988 (XDK 20871): it calls an inner function,
// 82869830 (the fuzzy match to FF XIII's Resolve, hooked until today), with two new zero arguments before the
// destination (r6, r7), the rest moved two places on. Hooked there, the hook read the destination as 0 and every
// front buffer was left without a host texture (a black screen).
REX_EXTERN(__imp__sub_82D2B518);  // tw2de: the game's D3DDevice_Resolve (was 82D2C598, 0x1080 high)
REX_EXTERN(__imp__sub_82D21D58);  // tw2de: the game's D3DDevice_BeginTiling (was 82D22DD8, 0x1080 high)
REX_EXTERN(__imp__sub_82D220C8);  // tw2de: the game's D3DDevice_EndTiling (was 82D23148, 0x1080 high)

// void D3DDevice_ClearF(D3DDevice*, DWORD Flags, const D3DRECT *pRect,
//                       const D3DVECTOR4 *pColor, float Z, DWORD Stencil) [0x822811A0]
// Z takes r7's slot, so Stencil arrives in r8.
void D3DDevice_ClearF_hook(u32 device, u32 flags, u32 rect_va, u32 color_va, double z,
                           u32 z_slot, u32 stencil) {
  // tw2de (2026-12-26, black gameplay): censused depth clears arrive with
  // z = 1280.0/100.0, which no guest passes on console (reversed-Z GEQUAL
  // geometry would cull the world there too), so f1 here is not holding the
  // guest's Z -- a hook-ABI misread. Name every out-of-range arrival with
  // its slot/stencil/colour pointer so one device log shows the population
  // and whether another slot carries a sane Z. ClearTargets sanitizes the
  // value to the reversed-Z far clear (0.0) meanwhile.
  if ((flags & 0x10) && !(z >= 0.0 && z <= 1.0)) {
    static std::atomic<unsigned> said_clearf{0};
    const unsigned n = said_clearf.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || n % 600 == 0) {
      char line[240];
      std::snprintf(line, sizeof(line),
                    "[clearf] out-of-range z %g (bits %016llX) flags %08X z_slot %08X stencil %u rect %08X "
                    "color %08X (%u so far)",
                    z, static_cast<unsigned long long>(std::bit_cast<uint64_t>(z)), flags, z_slot, stencil,
                    rect_va, color_va, n);
      TW2_PortLog(line);
    }
  }
  ClearRect rect;
  const bool has_rect = rect_va && ReadRect(rect_va, rect);
  float color[4] = {0, 0, 0, 0};  // unk_82001160 without one
  if (color_va)
    ReadVector4(color_va, color);
  Clear(device, flags, has_rect ? &rect : nullptr, color, float(z), stencil, false);
  // tw2de: the game's ClearF for the device work (its packets go to the ring sink).
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D17C38, device, flags, rect_va, color_va, z, 0u, stencil);
}

// void D3DDevice_Clear(D3DDevice*, DWORD Count, const D3DRECT *pRects, DWORD Flags,
//     D3DCOLOR Color, float Z, DWORD Stencil) [0x822812C8]: ClearF with the
// color as a vector (XMLoadColor: each byte as 1 + b / 2^23, scaled by
// 2^23 / 255 and offset), per rect. Z takes r8's slot.
void D3DDevice_Clear_hook(u32 device, u32 count, u32 rects_va, u32 flags, u32 color_argb,
                          double z, u32 /*z_slot*/, u32 stencil) {
  const float scale = std::bit_cast<float>(0x47008081u);  // aG, unk_82001150
  auto channel = [scale](u32 byte) {
    return std::fmaf(std::bit_cast<float>(0x3F800000u | (byte & 0xFF)), scale, -scale);
  };
  const float color[4] = {channel(color_argb >> 16), channel(color_argb >> 8),
                          channel(color_argb), channel(color_argb >> 24)};
  if (!rects_va) {
    Clear(device, flags, nullptr, color, float(z), stencil, false);
    return;
  }
  for (u32 i = 0; i < count; ++i) {
    ClearRect rect;
    if (ReadRect(rects_va + i * 16, rect))
      Clear(device, flags, &rect, color, float(z), stencil, false);
  }
}

// void D3DDevice_Resolve(D3DDevice*, DWORD Flags, const D3DRECT *pSourceRect,
//     D3DBaseTexture *pDestTexture, const D3DPOINT *pDestPoint, UINT DestLevel,
//     UINT DestSliceOrFace, const D3DVECTOR4 *pClearColor, float ClearZ,
//     DWORD ClearStencil, const D3DRESOLVE_PARAMETERS *pParameters) [0x8222D6C8]
// ClearZ is in f1 and takes the first stack slot; ClearStencil and pParameters
// are in the two after it.
void D3DDevice_Resolve_hook(u32 device, u32 flags, u32 rect_va, u32 dest_texture, u32 point_va,
                            u32 dest_level, u32 dest_slice, u32 color_va, double clear_z,
                            u32 /*z_slot*/, u32 clear_stencil, u32 parameters) {
  tw2de::renut_gpu::NoteFrameOp('R', dest_texture, flags);
  // tw2de (2026-12-22): which surface the resolve reads, beside which surface the draws write.
  //
  // The resolve takes its source from the low bits of the flags: 0-3 a render target, 4 the depth surface. This prints
  // that surface's guest texture address, the same field the draw probe prints for a draw's render target, so one log
  // says whether the frame is resolved from the surface the UI and the scene are drawn into. The screen is black with
  // every draw recorded and every present landing, so that comparison is the next fact to have.
  {
    static std::atomic<int64_t> next_ms{0};
    const u32 source = flags & 7;
    const u32 source_va = source == 4 ? LoadU32(device + d3d::kDeviceOffsetDepthStencil)
                                      : LoadU32(device + d3d::kDeviceOffsetRenderTargets + source * 4);
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    int64_t next = next_ms.load(std::memory_order_relaxed);
    if (now >= next && next_ms.compare_exchange_strong(next, now + 5000, std::memory_order_relaxed)) {  // perf: 5 s, was 1 s
      char line[200];
      std::snprintf(line, sizeof(line), "resolve 1s: source %s %08X -> destination texture %08X, flags %X",
                    source == 4 ? "depth surface" : "render target", source_va, dest_texture, flags);
      TW2_PortLog(line);
    }
  }
  ClearRect rect;
  const bool has_rect = rect_va && ReadRect(rect_va, rect);
  // tw2de (2026-11-10, FF XIII-2's black screen: its front buffers have no host texture): the first resolves'
  // arguments and their destination's header words.
  if (REXCVAR_GET(tw2de_diag_log)) {
    static std::atomic<int> logged{0}, logged_tiles{0};
    // the first 24, and the first 24 of a tile's (a rect not starting at 0 or not the whole screen: the scene's tiles)
    const bool tile_rect = has_rect && (rect.x1 != 0 || rect.y1 != 0 || rect.x2 != 1280 || rect.y2 != 720);
    if (logged.fetch_add(1) < 24 || (tile_rect && logged_tiles.fetch_add(1) < 24)) {
      std::string words;
      if (const auto *h = GuestPtr<const be_u32>(dest_texture))
        for (int i = 0; i < 13; ++i)
          words += fmt::format(" {:08X}", u32(h[i]));
      i32 px = -1, py = -1;
      if (const auto *p = GuestPtr<const be_u32>(point_va)) {
        px = i32(u32(p[0]));
        py = i32(u32(p[1]));
      }
      RGPU_INFO("[resolve] flags {:08X} rect {} ({},{})-({},{}) point ({},{}) dest {:08X} level {} slice {} params "
                "{:08X};{}",
                flags, has_rect, has_rect ? rect.x1 : 0, has_rect ? rect.y1 : 0, has_rect ? rect.x2 : 0,
                has_rect ? rect.y2 : 0, px, py, dest_texture, dest_level, dest_slice, parameters, words);
    }
  }
  // tw2de (2026-12-16): a resolve of a zero-area region is what traps the guest. Its own surface-copy maths divides by
  // the rect's width and height (sub_82D2C080: divwu then twi 6,divisor,0), so a rect with x2 <= x1 or y2 <= y1 makes
  // it take the divide-by-zero trap - four times on the render thread in the 14:30 run, each of them non-fatal but
  // computed from a zero. The trap is the symptom; this line names the rect and the destination's own header so the
  // next log says which of the two is empty. Capped: once, then every 600th.
  if (has_rect && (rect.x2 <= rect.x1 || rect.y2 <= rect.y1)) {
    static std::atomic<uint64_t> degenerate{0};
    const uint64_t n = degenerate.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n % 600 == 0) {
      std::string words;
      if (const auto *h = GuestPtr<const be_u32>(dest_texture))
        for (int i = 0; i < 13; ++i)
          words += fmt::format(" {:08X}", u32(h[i]));
      RGPU_INFO("[resolve] zero-area rect ({},{})-({},{}) flags {:08X} dest {:08X} level {} slice {} ({} time(s));{}",
                rect.x1, rect.y1, rect.x2, rect.y2, flags, dest_texture, dest_level, dest_slice,
                static_cast<unsigned long long>(n), words);
    }
  }
  i32 dest_x = 0, dest_y = 0;
  if (const auto *p = GuestPtr<const be_u32>(point_va)) {
    dest_x = i32(u32(p[0]));
    dest_y = i32(u32(p[1]));
  }
  Resolve(device, flags, has_rect ? &rect : nullptr, dest_texture, dest_x, dest_y, dest_level,
          dest_slice, color_va, float(clear_z), clear_stencil, parameters);
  // tw2de: the game's Resolve for the device work.
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D2B518, device, flags, rect_va, dest_texture, point_va,
                                      dest_level, dest_slice, color_va, clear_z, 0u, clear_stencil, parameters);
}

// void D3DDevice_BeginTiling(D3DDevice*, DWORD Flags, DWORD Count,
//     const D3DRECT *pTileRects, const D3DVECTOR4 *pClearColor, float ClearZ,
//     DWORD ClearStencil) [0x822788A0]
// The surfaces bound from here to EndTiling are backed by targets covering
// every tile (SetTilingExtentLocked). N&B's BeginTiling clears with Z 0.0 and
// stencil 0 (its ClearZ and ClearStencil go unused), unless the device records
// a one-pass Z pass (Flags3 0x20); its ring segment for the tiles is left out.
void D3DDevice_BeginTiling_hook(u32 device, u32 flags, u32 count, u32 rects_va, u32 color_va,
                                double clear_z, u32 /*z_slot*/, u32 clear_stencil) {
  // tw2de: the surfaces bound from here to EndTiling are backed by targets covering every tile; the game's
  // BeginTiling then does the device work (its clears come through the hooked ClearF, its tile segment goes to the
  // ring sink and the draws are recorded once, on the full-size targets).
  std::vector<ClearRect> tiles;
  for (u32 i = 0; i < count; ++i) {
    ClearRect rect;
    if (!ReadRect(rects_va + i * 16, rect))
      break;
    tiles.push_back(rect);
  }
  if (REXCVAR_GET(tw2de_diag_log)) {  // tw2de (2026-11-10): FF XIII-2's tiles
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 8) {
      std::string r;
      for (const ClearRect &t : tiles)
        r += fmt::format(" ({},{})-({},{})", t.x1, t.y1, t.x2, t.y2);
      RGPU_INFO("[tiles] BeginTiling flags {:08X}, {} tiles:{}", flags, count, r);
    }
  }
  if (!IsRecordingCommandBuffer(device)) {
    FlushDeferredVertices(device);
    u32 width = 0, height = 0;
    for (const ClearRect &rect : tiles) {
      width = std::max(width, u32(rect.x2));
      height = std::max(height, u32(rect.y2));
    }
    render_thread::Queue([tiles, width, height] {
      const ::renut::gpu::rtw::Scope rtw_misc(::renut::gpu::rtw::kMiscItems);  // tw2de (2026-11-05, [rtwork])
      SetTilingExtentLocked(width, height);
      SetTilesLocked(tiles.data(), u32(tiles.size()));
    });
  }
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D21D58, device, flags, count, rects_va, color_va, clear_z, 0u,
                                      clear_stencil);
}

// HRESULT D3DDevice_EndTiling(D3DDevice*, DWORD ResolveFlags, const D3DRECT *pResolveRects,
//     D3DBaseTexture *pDestTexture, const D3DVECTOR4 *pClearColor, float ClearZ, DWORD ClearStencil,
//     const D3DRESOLVE_PARAMETERS *pParameters)
// tw2de: the game's own EndTiling (its per-tile resolves come through the hooked Resolve, each reading its rect
// from the full-size target), then the host's tiling state is dropped.
u32 D3DDevice_EndTiling_hook(u32 device, u32 resolve_flags, u32 rects_va, u32 dest_texture, u32 color_va,
                             double clear_z, u32 /*z_slot*/, u32 clear_stencil, u32 parameters) {
  const u32 result = rex::ppc::GuestToHostFunction<u32>(__imp__sub_82D220C8, device, resolve_flags, rects_va,
                                                         dest_texture, color_va, clear_z, 0u, clear_stencil,
                                                         parameters);
  if (!IsRecordingCommandBuffer(device)) {
    render_thread::Queue([] {
      const ::renut::gpu::rtw::Scope rtw_misc(::renut::gpu::rtw::kMiscItems);  // tw2de (2026-11-05, [rtwork])
      SetTilingExtentLocked(0, 0);
      SetTilesLocked(nullptr, 0);
    });
  }
  return result;
}

#if 0  // tw2de: N&B-only (export, Present and shader setters run as the game's own code)
// void D3DDevice_BeginExport(D3DDevice*, DWORD Index, D3DResource*, DWORD Flags)
// [0x82269618]. The renderer finds a draw's memexport streams in its shaders.
void D3DDevice_BeginExport_hook(u32 device, u32 index, u32 resource, u32 flags) {
  native::BeginExport(native::DeviceAt(device), index, resource, flags);
}

// void D3DDevice_EndExport(D3DDevice*, DWORD Index, D3DResource*, DWORD Flags)
// [0x822693B0]: the resource is busy until the current fence, which completes
// once the render thread has written the stream's results.
void D3DDevice_EndExport_hook(u32 device, u32 index, u32 resource, u32 flags) {
  native::EndExport(native::DeviceAt(device), index, resource, flags);
}

// void D3DDevice_Present(D3DDevice*) [0x82654778]: the automatic back buffer
// resolved into the automatic front buffer, then Swap. N&B creates its device
// without an automatic front buffer, so its callers (XUI, the threaded movie
// player) have nothing to resolve to.
void D3DDevice_Present_hook(u32 device) {
  native::Device d = native::DeviceAt(device);
  if (!d)
    return;
  FlushDeferredVertices(device);
  float viewport[6];
  for (u32 i = 0; i < 6; ++i)
    viewport[i] = d.F(0x3168 + i * 4);
  i32 scissor[4];
  for (u32 i = 0; i < 4; ++i)
    scissor[i] = i32(d.W(native::off::ScissorRect + i * 4));
  native::SetRenderTarget(d, 0, d.W(native::off::AutoBackBuffer));
  // SynchronizeToPresentationInterval (0x8228A748): its swap callback and wait
  // go into the ring; the swap is pending.
  native::SetPredication(d, 0);
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) | d3d::kSwapFlagPending);
  const u32 front_buffer = d.W(native::off::AutoFrontBuffer);
  if (front_buffer)
    Resolve(device, 0, nullptr, front_buffer, 0, 0, 0, 0, 0, 1.0f, 0, 0);
  native::KickOff(device);
  native::SetViewport(d, viewport[0], viewport[1], viewport[2], viewport[3], viewport[4],
                      viewport[5]);
  native::SetScissorRect(d, scissor[0], scissor[1], scissor[2], scissor[3]);
  native::Swap(device, front_buffer, device + 0x3608);
}

// void D3DDevice_SetVertexShader(D3DDevice*, D3DVertexShader*) [0x8222A0A8]
void D3DDevice_SetVertexShader_hook(u32 device, u32 shader) {
  native::SetVertexShader(native::DeviceAt(device), shader);
}

// void D3DDevice_SetPixelShader(D3DDevice*, D3DPixelShader*) [0x82226730]
void D3DDevice_SetPixelShader_hook(u32 device, u32 shader) {
  native::SetPixelShader(native::DeviceAt(device), shader);
}
#endif


} // namespace

TW2DE_RENUT_DEVICE_HOOK(sub_82D12838, D3DDevice_DrawVertices_hook)  /* tw2de: was sub_82D138B8, the table is 0x1080 high */  /* N&B sub_8222C7A0 */;  // D3DDevice_DrawVertices
TW2DE_RENUT_DEVICE_HOOK(sub_82D12C50, D3DDevice_DrawIndexedVertices_hook)  /* tw2de: was sub_82D13CD0, the table is 0x1080 high */  /* N&B sub_826567C8 */;  // D3DDevice_DrawIndexedVertices
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK_SHARED(sub_82230838, D3DDevice_DrawIndexedTessellatedVertices_hook);  // D3DDevice_DrawIndexedTessellatedVertices
TW2DE_RENUT_DEVICE_HOOK(sub_82D12210, D3DDevice_DrawVerticesUP_hook)  /* tw2de: was sub_82D13290, the table is 0x1080 high */  /* N&B sub_8222E520 */;  // D3DDevice_DrawVerticesUP
TW2DE_RENUT_DEVICE_HOOK(sub_82D12798, D3DDevice_DrawIndexedVerticesUP_hook)  /* tw2de: was sub_82D13818, the table is 0x1080 high */  /* N&B sub_82656728 */;  // D3DDevice_DrawIndexedVerticesUP
TW2DE_RENUT_DEVICE_HOOK(sub_82D11D50, D3DDevice_BeginVertices_hook)  /* tw2de: was sub_82D12DD0, the table is 0x1080 high */  /* N&B sub_8222CC50 */;  // D3DDevice_BeginVertices
TW2DE_RENUT_DEVICE_HOOK(sub_82D17C38, D3DDevice_ClearF_hook)  /* tw2de: was sub_82D18CB8, the table is 0x1080 high */  /* N&B sub_822811A0 */;  // D3DDevice_ClearF
// tw2de: not hooked (the game's own code runs): D3DDevice_Clear_hook
TW2DE_RENUT_DEVICE_HOOK(sub_82D2B518, D3DDevice_Resolve_hook)  /* tw2de: was sub_82D2C598, the table is 0x1080 high */  /* N&B sub_8222D6C8 */;  // D3DDevice_Resolve
TW2DE_RENUT_DEVICE_HOOK(sub_82D21D58, D3DDevice_BeginTiling_hook)  /* tw2de: was sub_82D22DD8, the table is 0x1080 high */;  // D3DDevice_BeginTiling (tw2de: manual match)
TW2DE_RENUT_DEVICE_HOOK(sub_82D220C8, D3DDevice_EndTiling_hook)  /* tw2de: was sub_82D23148, the table is 0x1080 high */  /* N&B sub_82212328 */;  // D3DDevice_EndTiling
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK_SHARED(sub_82269618, D3DDevice_BeginExport_hook);  // D3DDevice_BeginExport
// tw2de: not hooked (the game's own code runs): D3DDevice_EndExport_hook
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK_SHARED(sub_82654778, D3DDevice_Present_hook);  // D3DDevice_Present
// tw2de: not hooked (the game's own code runs): D3DDevice_SetVertexShader_hook
// tw2de: not hooked (the game's own code runs): D3DDevice_SetPixelShader_hook
