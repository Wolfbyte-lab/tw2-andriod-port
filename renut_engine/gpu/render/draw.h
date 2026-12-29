/**
 * @file    gpu/render/draw.h
 * @brief   Guest draws, clears and resolves, recorded from the D3D device's
 *          state at the time of the call.
 *
 * The hooked D3D entry points hand over the call's arguments; everything else
 * (bound shaders, declaration, streams, textures, render targets, render state
 * and constants) is read from a snapshot of the guest D3DDevice, which the
 * game's Set* calls and inline state writes keep current: taken at the call
 * (queued.h) or when a command buffer recorded it. These run on the render
 * thread (render_thread.h) and require State().mutex.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/backend/video.h"

namespace renut::gpu {

// tw2de (2026-10-19, render-thread proposal 1, tw2de_renut_store_cards): whether no page of the guest range at
// 'data' (physical memory, through any of its views) was written since interval 'proven' (CardsInterval at the time),
// reading and clearing its cards as the vertex copies' proof does; and the current interval (one per kick).
bool GuestRangeCardsClean(const u8 *data, size_t bytes, uint64_t proven);
uint64_t CardsInterval();
// TW2 (2026-11-13, tw2de_dynamic_texture_rows): after GuestRangeCardsClean has taken a range's cards, whether its
// physical page 'page' was found written in or after interval 'proven' (or the page before it: a store marks its first
// byte's page only).
bool GuestPageWrittenSince(u32 page, uint64_t proven);

struct DrawCall {
  u32 primitive = 0;  // D3DPRIMITIVETYPE (Xenos primitive type)
  // Non-indexed: 'count' vertices from start_vertex.
  // Indexed: 'count' indices from start_index; vertex = base_vertex + index.
  bool indexed = false;
  u32 start_vertex = 0;
  u32 count = 0;
  i32 base_vertex = 0;
  u32 start_index = 0;

  // DrawIndexedTessellatedVertices: 'primitive' is a patch type (triangle or
  // quad patches), base_vertex the first patch and 'count' the patch count;
  // in adaptive mode the indices from start_index on are the patches' edge
  // tessellation factors. Drawn as one instance per patch
  // (renutVertexRegisters in shader_common.h).
  bool tessellation = false;

  // Draw*UP / Begin*Vertices: stream 0 comes from here instead of its fetch
  // constant, and indices (when indexed) from up_indices: copies the renderer
  // owns, taken when the game's data was complete (queued.h).
  const u8 *up_vertices = nullptr;
  u32 up_stride = 0;
  u32 up_vertex_count = 0;
  const u8 *up_indices = nullptr;
  bool up_indices_32 = false;
};

// Reads the guest vertex buffers (and vertex fetch buffers) the draws recorded
// since the last call use into their host copies. Draws leave the reads for
// the device's KickOff, which calls this, as the GPU reads them only once the
// ring is kicked; the game may write them after the draw call until then.
// Also before the command list is submitted.
void FlushVertexFillsLocked();

// The float constants of a replayed draw: the groups of four registers its
// command buffer had set by the draw (m_Pending bit 63 - group) are in the
// draw's snapshot, the rest are the running device's.
struct ReplayConstants {
  const u8 *running = nullptr;
  uint64_t vs_set = 0, ps_set = 0;
  // Groups written since the last draw of this replay that uploaded its
  // constants (same bit order), which only those need comparing: Replay
  // gathers each op's writes, the upload consumes them. 'replay' tells
  // replays apart (0: unknown, compare everything); within one the running
  // device is the same.
  uint64_t *vs_dirty = nullptr, *ps_dirty = nullptr;
  uint64_t replay = 0;
};

// A draw from a device state snapshot (kDeviceSnapshotSize bytes laid out as
// the guest D3DDevice). Without 'replay', every float constant is the
// snapshot's.
bool DrawStateLocked(const u8 *device_state, const DrawCall &call,
                     const ReplayConstants *replay = nullptr);

// tw2de (2026-10-20, from sa2-nx, tw2de_renut_chain_reuse): set by backend/queued.cpp around a draw of its delta chain
// (tw2de_renut_snapshot_deltas): the device chunks that changed since the chain's previous draw. The chain's chunks: the
// 30 of 64 bytes before the float constants (device bytes 0-1919), then the bool constants on: tw2de (N&B's
// 12,712-byte snapshot) 41 (10112-12711, the last one 40 bytes); SA2 47 (10112-13087). 'seq' numbers the chain's draws (consecutive, from 2; a whole copy marks every chunk); 0 for
// any other draw. A memo of a draw's derived state is valid for the next draw when its seq is the memo's + 1 and none
// of the chunks it reads changed.
struct ChainHint {
  uint64_t seq = 0;
  uint64_t changed[2] = {};
};
extern ChainHint g_chain_hint;
// tw2de (2026-10-20): the next ChainHint::seq, shared by every producer of hints (backend/queued.cpp's delta chain,
// guest/command_buffers.cpp's replays): a producer whose number is not its previous one + 1 had another draw in between
// and marks every chunk changed.
uint64_t NextChainSeq();
constexpr u32 kChainHeadChunks = 30;
constexpr u32 kChainTailBegin = 10112;
// The chain chunk of a device byte outside the float constants.
constexpr u32 ChainChunkOf(u32 device_offset) {
  return device_offset < kChainTailBegin ? device_offset / 64 : kChainHeadChunks + (device_offset - kChainTailBegin) / 64;
}
// Whether any chunk of device bytes [first, last] changed (both outside the float constants, on the same side).
inline bool ChainChanged(const ChainHint &h, u32 first, u32 last) {
  for (u32 c = ChainChunkOf(first); c <= ChainChunkOf(last); ++c) {
    if ((h.changed[c / 64] >> (c % 64)) & 1)
      return true;
  }
  return false;
}

struct ClearRect {
  i32 x1, y1, x2, y2;
};

// Predicated tiling (D3DDevice_BeginTiling .. EndTiling): the tile rects, in
// screen space; count 0 ends tiling. A draw predicated to one tile
// (d3d::kDeviceOffsetPredication) is set up for that tile's EDRAM, which the
// GPU resolves to the tile's rect: the host cuts it to the rect, offsetting
// it there unless its viewport spans the screen (see ComputeViewport).
void SetTilesLocked(const ClearRect *rects, u32 count);

// The predication mask of the RunCommandBuffer being replayed, which the
// replayed draws' own masks narrow; ~0 outside a replay. Returns the previous.
u32 SetReplayPredicationLocked(u32 mask);

// tw2de census2 (2026-12-24): the maximally-decisive measurement replacing
// the 48-distinct census. Whole frames at presents ~800/1400/3000 plus the
// first frame with a 1280-wide RT draw (and the next, whole), every
// 1280-wide RT draw + clear + resolve in frame order, quota per phase.
// Pure helpers here so the host harness unit-tests the phase/blend logic
// the device log depends on. Line budget: 4 phases x 26 + 16 escape
// first-occurrences + 4 PS dumps x <=13 = <=172 lines, no per-frame spam.
constexpr u32 kCensus2QuotaPerPhase = 50;  // build 621: split consts/binds lines ride the tail ring
// tw2de (2026-12-27, build 613 census tail): a gameplay frame has hundreds of ops, so a first-come quota spends
// itself on the early passes and never reaches the composite/lighting draws at the frame's end -- the ones the
// colour audit needs. The quota is split instead: the first kCensus2HeadOps ops log as they happen, the last
// kCensus2TailOps are kept in a ring and logged when the frame ends; header + summary take the other two lines.
constexpr u32 kCensus2HeadOps = 12;
constexpr u32 kCensus2TailOps = 36;  // build 621: a draw is up to 5 lines (main+consts+3 bind chunks)
// tw2de (2026-12-27, rev 6): phase 0 is captured whole, not head and tail, so the world's draws are not lost in the
// skipped middle. This caps it in log lines (a draw is up to 5 of them), so the log stays bounded whatever the frame
// does; a gameplay frame in the 7-k542 run had 2,037 draws.
constexpr u32 kCensus2FullCap = 8192;
static_assert(2 + kCensus2HeadOps + kCensus2TailOps == kCensus2QuotaPerPhase);
// tw2de (2026-12-27, tw2-census2 gameplay phases): the phases fire on gameplay, not on fixed presents. A menu frame
// draws about twenty draws, gameplay hundreds, so the first frame whose draw count reaches kCensus2GameplayDraws is
// phase 0 and the rest follow kCensus2PhaseStep presents after it. kCensus2FallbackPresent is the last resort only,
// for a run that never crosses at all: the phases then fire from it and every header and summary says FALLBACK. A
// crossing always wins, whenever it comes: if one arrives after a fallback base, the base moves to that frame and the
// phases fire again from it, and the header says which base it replaced. So a log can never be read as gameplay when
// it is menus, nor as menus when the run did reach gameplay.
constexpr u32 kCensus2GameplayDraws = 200;
constexpr uint64_t kCensus2FallbackPresent = 3000;
constexpr uint64_t kCensus2PhaseStep[4] = {0, 200, 600, 1200};
constexpr uint64_t kCensus2PhaseSlack = 180;  // presents after a phase's target that still count as that phase
constexpr u32 kCensus2EscapeCap = 16;
constexpr u32 kCensus2PsDumpCap = 4;
constexpr u32 kCensus2PsDumpLines = 12;
// tw2de (2026-12-26, tw2-vs-space): the vertex shader's counterpart: the lines that decide what space its exported
// position is in, so that a run proves the classification instead of asserting it.
constexpr u32 kCensus2VsDumpCap = 4;
constexpr u32 kCensus2VsDumpLines = 12;
// PS GLSL lines that decide the output form, for the census dump. The
// build-566 dump took the first five lines mentioning oC0/tfetch/g_C,
// which are always the translator's declarations (tfetch2D prototypes,
// the g_C define, "out vec4 oC0;") - BEA/C14B/UI bodies stayed unknown.
// Skip declarations/defines, keep body lines: oC0/oC1 assignments first
// (the output form), then tfetch calls and g_C uses, in source order
// within each group, capped at kCensus2PsDumpLines.
inline std::vector<std::string> Census2SelectPsGlslLines(std::string_view glsl) {
  std::vector<std::string> assigns, uses;
  for (size_t pos = 0; pos < glsl.size();) {
    const size_t eol = glsl.find('\n', pos);
    const size_t end = eol == std::string_view::npos ? glsl.size() : eol;
    std::string_view line = glsl.substr(pos, end - pos);
    pos = end + 1;
    const size_t first = line.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
      continue;
    line = line.substr(first);
    const bool decl = line.starts_with("vec4 tfetch") || line.starts_with("#define") ||
                      line.starts_with("layout(") || line.starts_with("uniform ") ||
                      line.starts_with("out vec4") || line.starts_with("in vec4");
    if (decl)
      continue;
    const bool oc_assign =
        (line.starts_with("oC0") || line.starts_with("oC1")) &&
        line.find('=') != std::string_view::npos;
    if (oc_assign)
      assigns.emplace_back(line.substr(0, 220));
    else if (line.find("tfetch") != std::string_view::npos ||
             line.find("g_C(") != std::string_view::npos)
      uses.emplace_back(line.substr(0, 220));
  }
  std::vector<std::string> out;
  for (auto &l : assigns) {
    if (out.size() >= kCensus2PsDumpLines)
      return out;
    out.push_back(std::move(l));
  }
  for (auto &l : uses) {
    if (out.size() >= kCensus2PsDumpLines)
      return out;
    out.push_back(std::move(l));
  }
  return out;
}
// tw2de (2026-12-26, tw2-vs-space): the VS GLSL lines that decide the position's space: the oPos assignments first
// (what the shader writes; the port's own epilogue is the last of them), then the fetches and constants it writes
// them from, in source order within each group, capped at kCensus2VsDumpLines. Declarations and defines are skipped,
// as in the PS dump: the header's "out vec4 oPos"/"#define oPos" are every shader's, not this one's.
inline std::vector<std::string> Census2SelectVsGlslLines(std::string_view glsl) {
  std::vector<std::string> assigns, uses;
  for (size_t pos = 0; pos < glsl.size();) {
    const size_t eol = glsl.find('\n', pos);
    const size_t end = eol == std::string_view::npos ? glsl.size() : eol;
    std::string_view line = glsl.substr(pos, end - pos);
    pos = end + 1;
    const size_t first = line.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
      continue;
    line = line.substr(first);
    const bool decl = line.starts_with("#define") || line.starts_with("layout(") ||
                      line.starts_with("uniform ") || line.starts_with("in ") || line.starts_with("out ");
    if (decl)
      continue;
    if (line.starts_with("oPos") && line.find('=') != std::string_view::npos)
      assigns.emplace_back(line.substr(0, 220));
    else if (line.find("vfetch") != std::string_view::npos || line.find("g_C(") != std::string_view::npos)
      uses.emplace_back(line.substr(0, 220));
  }
  std::vector<std::string> out;
  for (auto &l : assigns) {
    if (out.size() >= kCensus2VsDumpLines)
      return out;
    out.push_back(std::move(l));
  }
  for (auto &l : uses) {
    if (out.size() >= kCensus2VsDumpLines)
      return out;
    out.push_back(std::move(l));
  }
  return out;
}
// Phase index 0..3 for 'frame' (TextureFrameLocked present count), or -1.
// first_1280 is the first frame a 1280-wide RT draw was seen (0 = none
// yet); its phase covers that frame (from detection) and the next whole
// frame, unless it coincides with a fixed phase.
inline int Census2PhaseForFrame(uint64_t frame, uint64_t first_1280) {
  if (frame == 800) return 1;
  if (frame == 1400) return 2;
  if (frame == 3000) return 3;
  if (first_1280 && (frame == first_1280 || frame == first_1280 + 1) &&
      first_1280 != 800 && first_1280 != 1400 && first_1280 != 3000 &&
      first_1280 + 1 != 800 && first_1280 + 1 != 1400 && first_1280 + 1 != 3000)
    return 0;
  return -1;
}
// Force-opaque full blend/mask family (target 0): the effective blend word
// and colour mask. Rewrites every state that can zero RGB while alpha
// stays ~1: SrcAlpha/SrcAlphaSat/blend-factor/constant-alpha source (any
// dst, Add), premultiplied One/InvSrcAlpha(-factor), InvSrcAlpha/Zero,
// ZERO/ONE, Subtract/RevSubtract/Min ops, and any mask missing an RGB bit
// (mask forced to 0xF; blend passthrough only when the blend itself is in
// the family). Passthrough is 0x00010001 (One/Zero colour+alpha), so a
// source alpha of 1 is preserved verbatim. Intentionally NOT rewritten:
// One/One additive (glow/light accumulation), multiply family
// (DstColor/SrcColor sources), Max op, mask 0x7 (alpha-only missing: the
// clear's alpha 1 stands), MRT targets 1-3, and draws with no pixel
// shader (no oC0 to pass through; forcing their mask could write
// undefined colour from a depth prepass).
struct Census2Blend { u32 blend; u32 mask; bool rewritten; };
inline Census2Blend Census2ForceOpaque(u32 blend, u32 mask, bool has_ps) {
  Census2Blend out{blend, mask, false};
  if (!has_ps)
    return out;
  const u32 src = blend & 0x1F, op = (blend >> 5) & 7, dst = (blend >> 8) & 0x1F;
  const bool family =
      op == 1 || op == 2 || op == 4 ||  // Subtract / Min / RevSubtract
      (op == 0 && (src == 6 || src == 16 || src == 12 || src == 14 || src == 0 ||
                   (src == 1 && (dst == 7 || dst == 13 || dst == 15)) ||
                   (src == 7 && (dst == 0 || dst == 7 || dst == 1))));
  if (family && blend != 0x00010001u) {
    out.blend = 0x00010001u;
    out.rewritten = true;
  }
  if ((mask & 0x7u) != 0x7u) {
    out.mask = mask | 0xFu;
    out.rewritten = true;
  }
  return out;
}

// Exponent-bias contract (Xenos): a colour write is scaled by
// 2^RB_COLOR_INFO.color_exp_bias (bits 20-25, signed) before blending/store
// (Xenia dxbc OM: oC *= 2^bias, all channels); a resolve scales by
// 2^RB_COPY_DEST_INFO.copy_dest_exp_bias, which D3D encodes in the Resolve
// flags' top six bits (D3DRESOLVE_EXPONENTBIAS(Bias) = Bias << 26, "bias
// applied to float number before formatting"), then converts to the
// destination format (fixed-point destinations clamp). A texture fetch then
// scales by 2^exp_adjust (already implemented, draw.cpp FillTextures).
// TW2 census2 chain: HDR target bias +4, resolve flags F0000000 = -4 << 26,
// fetch exp 0: net exponent 0. The biases cancel; ignoring both in a float
// host chain is value-preserving except destination clamping/precision.
inline int ColorExpBiasFromColorInfo(u32 color_info) {
  return int32_t((color_info >> 20) & 0x3Fu) << 26 >> 26;
}
inline int ResolveExpBiasFromFlags(u32 flags) { return int32_t(flags) >> 26; }
inline int ExpBiasNetExponent(u32 color_info, u32 resolve_flags, int fetch_exp_adjust) {
  return ColorExpBiasFromColorInfo(color_info) + ResolveExpBiasFromFlags(resolve_flags) +
         fetch_exp_adjust;
}

// D3DDevice_ClearF. flags: 0x1-0x8 render targets 0-3, 0x10 depth, 0x20 stencil.
void ClearStateLocked(const u8 *device_state, u32 flags, const ClearRect *rect,
                      const float color[4], float depth, u32 stencil);

// D3DDevice_Resolve. flags & 7: source (0-3 render target, 4 depth);
// 0x100 clear the color target after, 0x200 clear depth/stencil after.
// 'dest_format': the destination header's fetch constant when the resolve was
// issued, or nullptr to read the header now.
struct HostTexture;

// tw2de (2026-10-19, tw2de_renut_depth_words_lazy): 'dest' (a depth resolve destination) is read through its words:
// writes them now if its last resolve did not (from the unchanged source), and from now on at every resolve.
void EnsureDepthWordsLocked(HostTexture &dest);

void ResolveStateLocked(const u8 *device_state, u32 flags, const ClearRect *source_rect,
                        u32 dest_texture_va, const d3d::TextureFetchConstant *dest_format,
                        i32 dest_x, i32 dest_y, u32 dest_level, u32 dest_slice,
                        const float clear_color[4], float clear_depth, u32 clear_stencil);

// Reads render target 'source' (0-3) of the device state back for the CPU:
// what a color resolve of its rect (0, 0, width, height) into an X8R8G8B8
// texture would write, untiled, as width x height guest words (bytes
// FF RR GG BB each), row after row; the host texels a guest pixel covers at
// the target's render scale are averaged. 'width' and 'height' come back
// clamped to the target. Submits the open command list and waits for the GPU.
bool ReadRenderTargetLocked(const u8 *device_state, u32 source, u32 &width, u32 &height,
                            std::vector<u32> &words);

// What Swap scans out for the guest front buffer texture, or an empty image.
// tw2de: x1..y2 the Swap's scaler source rect (all 0: the whole texture); without them, the last Swap's.
PresentImage FrontBufferImageLocked(u32 texture_va, i32 x1, i32 y1, i32 x2, i32 y2);
PresentImage FrontBufferImageLocked(u32 texture_va);
// BT3 (audit BT rank 8): the resolve-destination fallback's image, whole
// texture. Unlike the 5-argument form it does not overwrite the remembered
// scaler rect, so the no-argument form still means "the last Swap's".
PresentImage FrontBufferFallbackImageLocked(u32 texture_va);
// tw2de (2026-10-19): the texture at that address holds what a resolve wrote (not a new, uninitialised image).
bool FrontBufferWrittenLocked(u32 texture_va);

// A vertex declaration record at 'declaration_va' is being destroyed.
void ForgetVertexDeclarationLocked(u32 declaration_va);

// Once per guest Swap: ages the converted vertex stream cache and drops the
// streams no draw has read for a while.
void AdvanceStreamCacheFrameLocked();

// For the memory report: the converted vertex stream and index caches (the
// pool's host memory and what the copies in it take).
struct StreamCacheMemory {
  uint64_t pool_bytes = 0;
  uint64_t cached_bytes = 0;
  size_t streams = 0;
  size_t index_ranges = 0;
};
StreamCacheMemory StreamCacheMemoryLocked();

// tw2de (2026-10-27): textures made from memexport windows on the GPU (textures.cpp Upload): a tiled 2D level of
// whole blocks copied from the newest pending export window that holds it, untiled and byte-swapped by stream_convert_cs
// (its texture mode) into a buffer the level is copied from. A draw sampling such a texture does not wait for the
// exports (DrawNeedsExportFlush). deko3d only.
struct ExportUntile {
  u32 slot = 0;                // whose export buffer holds the window
  uint64_t source_offset = 0;  // of the level's storage (or its packed tail) there
  u32 pitch_blocks = 0;        // the tiling pitch
  u32 x_blocks = 0, y_blocks = 0;  // in a packed tail: where the level starts
  u32 blocks_w = 0, blocks_h = 0;
  u32 log2_block_bytes = 0;    // 2-4
  u32 endian = 0;
  u32 row_pitch = 0;           // of the destination rows (bytes)
  bool linear = false;         // tw2de (2026-10-30): a linear level (rows of pitch_blocks blocks), copied and swapped
};
// The pending export window holding all of [base, base + size) (physical), the newest: its slot and offset.
bool ExportWindowForRangeLocked(u32 base, u32 size, u32 &slot, uint64_t &offset);
// tw2de (2026-10-30, tw2de_memexport_zero_copy): the export windows are guest memory itself, through the GPU's
// mapping of all of physical memory: any level of a texture can be untiled from it on the GPU (UntileFromExportLocked
// with slot 0 and the physical address as the offset), pending exports or not. GuestRangeForGpuLocked first: the CPU's
// lines of the range cleaned to memory, so the GPU reads the game's writes.
bool ExportsZeroCopyLocked();
void GuestRangeForGpuLocked(u32 base, u32 size);
// And after the renderer itself wrote guest memory (the language pack's patches of the game's textures): cleaned whole.
void GuestRangeWrittenByHostLocked(u32 base, u32 size);
// tw2de (2026-10-30): the CPU's lines of the current slot's pending windows cleaned to memory, by the cards: right
// before the slot's lists are submitted (backend/video.cpp KickLocked; FinishRecordingLocked), since the kernels write
// guest memory itself once the GPU runs them. Nothing when the windows are not guest memory.
void CleanPendingExportsForGpuLocked();
// Whether [base, base + size) has pending exports at all.
// tw2de (2026-10-27, tw2de_diag_watch): the range overlaps the watched one.
bool WatchedRangeLocked(u32 base, u32 size);
// tw2de (2026-10-27): a fence wait's time (video.cpp), for the [burst] line.
void NoteGpuWaitMsLocked(double ms);
bool ExportsPendingForRangeLocked(u32 base, u32 size);
// Records the untile; 'out' is the level's rows (row_pitch apart) in a GPU buffer, ready to copy from.
bool UntileFromExportLocked(const ExportUntile &u, plume::RenderBufferReference &out);
// tw2de (2026-11-05, GPU untile): a tiled level from guest memory untiled on the GPU by the same kernel. Its storage
// ('guest', 'guest_bytes') is copied to the upload ring now (at record time, as the CPU untile reads it), then to the
// slot's stream buffer and untiled from there ('u': its layout; slot and source_offset are set here).
// tw2de (2026-11-05, the bursts): the render thread's work by kind ([rtwork], with tw2de_diag_vsync_timing): a
// Scope adds its wall time to a kind. Render thread only (g_log_ns: any thread).
namespace rtw {
enum Cat : uint32_t {
  kDraw = 0, kExportWait, kTargets, kGeometry, kExportStreams, kFetch, kTextures, kPipeline, kConstants, kClear,
  kResolve, kReplay, kReplayDraws, kShaderMake, kRelease, kKick, kMxPrepare, kMxCopyKernel, kMxComplete,
  kMxCompleteOutside, kGeoLookup, kGeoRead, kGeoTrack, kFrameItem, kPresent, kSubmitPublish, kWaitSlot, kLockWait,
  kHostShader, kDescribeFetch, kMiscItems, kKickVertexFills, kKickTextureFills, kDrawLookup, kPipeKey, kRecord, kDeclLookup,
  kHash, kBind, kJournal, kFlagCheck, kUnused,  // naming build: record-cost split sub-buckets
  kCount
};
extern double g_ms[kCount];
extern uint64_t g_rebinds, g_rebinds_avoided, g_pipe_skips;  // naming build ([move-root])
extern uint32_t g_n[kCount];
extern std::atomic<uint64_t> g_log_ns;  // deko3d.log's line writes (tw2de_renut_deko3d.cpp), any thread
extern uint64_t g_fill_stream_bytes, g_fill_copy_bytes;
// tw2de (2026-11-06, seen20): the lookups' counts: shader memo misses (FindShaderLocked), declarations built and
// cache clears (NativeDeclarationLocked); the stream fills by why no copy served them (TrackConvertedStream).
extern uint64_t g_shader_misses, g_decl_builds, g_decl_clears, g_decl_shared;
extern uint64_t g_fill_first_bytes, g_fill_changed_bytes, g_fill_waiting_bytes, g_fill_full_bytes, g_fill_untracked_bytes;  // tw2de (2026-11-05, seen18): the kicks' fills
extern bool g_in_replay;                // a command buffer replay is running (its draws: kReplayDraws too)
extern bool g_in_draw;                  // a draw is being recorded (kMxComplete then not also kMxCompleteOutside)
extern std::chrono::steady_clock::time_point g_frame_item_t0;  // the frame's present item began (device.cpp)
// TW2 (2026-11-13): inline. It was a call that called tw2de::frame_timing::On() (a function-static's guard), at every
// Scope, Span and DrawSegments: some thirty a draw, 1.2-1.8 % of the feed thread with the diagnostic off.
extern int g_on_state;  // -1: tw2de_diag_vsync_timing not read yet, 0 off, 1 on
bool OnInit();
inline bool On() { return g_on_state > 0 || (g_on_state < 0 && OnInit()); }
struct Scope {
  uint32_t cat;
  std::chrono::steady_clock::time_point t0;
  bool on;
  explicit Scope(uint32_t c) : cat(c), on(c != kUnused && On()) {
    if (on)
      t0 = std::chrono::steady_clock::now();
  }
  ~Scope() {
    if (on) {
      g_ms[cat] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ++g_n[cat];
    }
  }
  Scope(const Scope &) = delete;
  Scope &operator=(const Scope &) = delete;
};
// tw2de (2026-11-05, seen18): a Scope ended by hand (End) or at its end of life, whichever comes first.
struct Span {
  uint32_t cat;
  std::chrono::steady_clock::time_point t0;
  bool on;
  explicit Span(uint32_t c) : cat(c), on(c != kUnused && On()) {
    if (on)
      t0 = std::chrono::steady_clock::now();
  }
  void End() {
    if (on) {
      g_ms[cat] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ++g_n[cat];
      on = false;
    }
  }
  ~Span() { End(); }
  Span(const Span &) = delete;
  Span &operator=(const Span &) = delete;
};
// TW2 (2026-11-12, diagnostic): DrawStateLocked's wall time between its markers (Mark(i) adds the time since the last
// mark to g_seg_ms[i]), for the [rtwork] line's draw segments.
constexpr uint32_t kSegs = 13;
extern double g_seg_ms[kSegs];
struct DrawSegments {
  bool on;
  std::chrono::steady_clock::time_point last;
  DrawSegments() : on(On()) {
    if (on)
      last = std::chrono::steady_clock::now();
  }
  void Mark(uint32_t i) {
    if (!on)
      return;
    const auto now = std::chrono::steady_clock::now();
    g_seg_ms[i] += std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
  }
};
template <class F>
auto Timed(uint32_t cat, F &&f) -> decltype(f()) {
  Scope scope(cat);
  return f();
}
}  // namespace rtw

// tw2de (2026-11-05): the render thread's work this frame by kind, as an [rtwork] line when it was busy 40 ms or
// more (tw2de_diag_vsync_timing). The render thread, once a frame (device.cpp FrameBookkeepingLocked).
void RenderWorkReportLocked(uint64_t frame, double busy_ms);
bool UntileFromGuestLocked(ExportUntile u, const uint8_t *guest, uint32_t guest_bytes, plume::RenderBufferReference &out);

} // namespace renut::gpu
