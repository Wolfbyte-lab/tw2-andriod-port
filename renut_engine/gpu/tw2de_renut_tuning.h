// tw2de (2026-10-17): tw2de's tuning of Renut's renderer for the Switch's A57 and NVK, called from a few places
// in Renut's files (tools/renut_patches/tw2de.patch). Each part has its own key in the enhancement table
// (src/cpu/tw2de_enhancements.cpp); docs/renut-renderer-port.md describes them.
//
//   - Thread placement: Renut's render thread and its pipeline prebuild workers are plain std::threads, which libnx
//     starts on the process's default core. The render thread goes to tw2de_ring_core (the core tw2de's own ring
//     thread, the same job, is pinned to), the workers to tw2de_background_compile_core at a lower priority, and
//     there are tw2de_prewarm_threads of them. No effect on the PC.
//   - tw2de_renut_pipeline_cache: the driver's compiled pipelines persist in cache/renut_pipelines.bin (plume's
//     persistent VkPipelineCache, from UnleashedRecomp-NX), so a start builds the listed pipelines from the file
//     instead of compiling them (tw2de_mesa_disk_cache_off leaves Mesa's own disk cache off).
//   - tw2de_renut_precise_barriers: plume's barrier access masks derived from the layouts and declared accesses
//     instead of MEMORY_READ | MEMORY_WRITE on both sides, which NVK turns into cache flushes and invalidations
//     (UnleashedRecomp-NX's SwitchPreciseBarriers).
//   - tw2de_renut_pmull_hash (ARM only): the content hashes Renut takes of guest data every frame (vertex streams,
//     index ranges, texture samples and the CPU-written textures' contents) use tw2de's PMULL-folded 64-bit CRC
//     (me/masseffect/tw2de_pmull_fingerprint.h, tw2de_ring_pmull_fingerprint) instead of XXH3: half the instructions
//     per byte on the A57. The shader containers keep XXH3 (the shader cache is keyed by it).
#pragma once

#include <atomic>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include <xxhash.h>

namespace plume {
struct RenderDevice;
struct RenderPipeline;
}

// tw2de (2026-10-19): whether the generated code marks the store cards (app/src/cpu/tw2de_hot_guest.cpp).
extern "C" const bool g_tw2de_store_cards;

namespace tw2de::renut_gpu {

// tw2de (2026-10-19, CPU proposal 5): the switches the render thread reads per draw, read inline (they were
// out-of-line functions with a static guard each).
struct Latched {
  bool bool_spec = false;
  bool tess_grid = false;
  bool depth_only = false;
  bool output_trim = false;
  bool depth_words_view = false;
  bool tess_spec = false;
  bool alpha_spec = false;
  bool draw_resolves = false;
  bool resolve_skip = false;
  bool depth_words_lazy = false;
  bool depth_handover = false;
  bool depth24 = false;
  bool push_constants = false;
  bool kick_submit = false;
  bool late_input = false;
  bool ring_cleaner = false;
  bool push_constants_verify = false;
  bool diag_gpu_shaders = false;
  bool diag_trim_poison = false;
  bool half_pixel_offset = false;
  bool point_minmax_radius = false;
  bool depth_words_stencil = false;
  bool alpha_to_mask_test = false;
  bool blend_skip = false;
  bool exact_streams = false;
  bool keep_gpu_written = false;
  bool poison_slots = false;
  bool shared_dedupe = false;
  bool queue_notify_idle = false;
  bool neon_swap = false;
  bool capture_pool = false;
  bool push_point_only = false;
  bool pipeline_memo = false;
  bool cpu_memos = false;
  bool store_cards = false;
  bool store_cards_verify = false;
};
extern Latched g_latched;
extern std::atomic<bool> g_latched_ready;
extern std::atomic<int> g_ab_off;
void LatchTuning();
// tw2de (2026-10-19, render-thread proposal 11): always inline (it was emitted out of line and called 7 times a draw).
// work1033b movement: every On() helper below paid that acquire load
// (LDAR on armv8-a) again -- MakeKey alone asks BoolSpec/BlendSkip/
// OutputTrim/AlphaSpec, DrawStateLocked AlphaToMask/PointMinMax/
// SharedDedupe, stream checks ExactStreams/StoreCards: ~8-12 acquire
// loads a draw at ~1,477 draws/fr for a value that is written once
// (LatchTuning, then the release store) and never cleared or rewritten
// with different values. A thread that has once seen ready (acquire) or
// latched itself has the synchronisation it needs for the life of the
// process, so cache that fact thread-locally (the t_render_thread /
// flag-cache pattern already paid per item/ask in this tree; the TLS
// address is CSE'd within a function, the byte load replaces the LDAR
// and its ordering constraint). First call on a thread is unchanged,
// including the pre-existing concurrent-LatchTuning race at startup.
[[gnu::always_inline]] inline const Latched &Latch() {
  thread_local bool ready = false;
  if (!ready) [[unlikely]] {
    if (!g_latched_ready.load(std::memory_order_acquire))
      LatchTuning();
    ready = true;
  }
  return g_latched;
}

// A relative path from a key (renut_pipeline_list) next to the executable rather than in the working directory, which
// the Switch's loader does not promise to be the NRO's folder (tw2de's own caches live there too).
std::filesystem::path NextToExecutable(const std::string &path);

// tw2de (2026-10-23): the shader data (the shader store, the DKSH cache, the intermediates, the container cache, the
// variant and pipeline lists) in a "shaders" folder next to the executable. The first call makes the folder and moves
// those files there from the executable's folder, where earlier versions kept them (a rename: nothing is compiled
// again). Logs stay next to the executable. An absolute path is returned as it is.
std::filesystem::path ShaderDataPath(const std::string &path);

// Starts 'fn' on a thread that is never joined: a std::thread elsewhere, a pthread with 'stack_bytes' of stack on the
// Switch (std::thread::detach throws there, and std::thread cannot choose its stack). False when creation failed
// (work969: never throws; a caller that cannot run without the thread must check).
bool StartLongLivedThread(void (*fn)(), size_t stack_bytes);

// tw2de (2026-12-29, build 659, diff audit vs tw2de_nx): Android thread placement. On the Switch the
// guest main/render/background threads are pinned and prioritised (above); on Android every one of
// those bodies was empty, so render + guest main floated across the heterogeneous cores with the
// compile workers. PinCurrentThreadAndroid pins the calling thread to a core *set* by tier
// (2 = prime+big, 1 = big, 0 = little; topology read from sysfs at runtime, intersected with the
// allowed cpuset, never hardcoded) and optionally shifts its nice value (positive demotes,
// negative asks for a boost: work1010c -- the old body silently ignored a negative delta, so
// no caller could ever ask; whether Android grants it is read back in the [thread-pin] line,
// never assumed). work1013a: target clamped to [-4,19] (nothing here outranks the audio
// pump's -8, proven granted on the POCO ROM, work1012a -- "an unprivileged app can only
// demote" was wrong on this device), a boost never demotes, nice_target/errno logged, and
// opt-in tw2-prio-batch-bg.txt puts background/prebuild/verifier on SCHED_BATCH. Best-effort:
// any failure logs and continues. Escape: tw2-no-thread-pin.txt (census still logs).
// No-op off Android. Logs one [thread-pin] line per thread with sched_getcpu before/after,
// plus one log-only [prio-census] line (tid, nice/policy/mask readback; escape
// tw2-no-prio-census.txt) and the process RLIMIT_NICE/RLIMIT_RTPRIO once.
void PinCurrentThreadAndroid(const char *role, int tier, int nice_delta);
// work1013a: log-only [prio-census] line for the calling thread
// (escape tw2-no-prio-census.txt). No-op off Android. Used by the
// vblank/refresh pacing threads when sched-boost is off, so a
// baseline log still proves their actual nice/policy/mask.
void PrioCensusCurrentThread(const char *role);
// work1010c: tw2-sched-boost.txt, the opt-in Android translation of the Switch priority
// separation (render/vsync 0x2C above the game's 0x3B): render nice-4, guest-main nice-2,
// vblank + refresh threads pinned tier 1 at nice-4. Default off; the census lines
// ([sched-census], escape tw2-no-sched-census.txt) price it before it is ever asked for.
bool SchedBoostOn();
// On the render thread, as it starts (backend/render_thread.cpp).
void OnRenderThreadStart();
// On a pipeline prebuild worker, as it starts (render/pipeline.cpp).
void OnPrebuildWorkerStart();
// On any other background worker of the renderer, as it starts (the content verifier, render/draw.cpp): the
// background core and priority, as the prebuild workers.
void OnBackgroundThreadStart(const char *what);
// tw2de (2026-10-27): on a helper of the memexport results' copy to guest memory (render/draw.cpp, CopyHelpers),
// as it starts: the render thread's priority, on core 0 (index 0, the record worker's) or 2 (index 1, the compile
// threads'); the render thread waits for them, so nothing else of the renderer runs meanwhile.
void OnCopyHelperStart(uint32_t index);
// How many prebuild workers to start; Renut's own count off the Switch.
uint32_t PrebuildWorkers(uint32_t renut_count);
// tw2de_renut_upload_cached (the Switch only): the upload ring in CPU-cached memory (backend/video.cpp).
bool UploadCached();
// tw2de_renut_push_point_only: the draw's push constant only for point sprites (render/draw.cpp).
inline bool PushPointOnly() { return Latch().push_point_only && g_ab_off.load(std::memory_order_relaxed) != 4; }
// tw2de_renut_pipeline_memo (2026-10-19, CPU proposal 6): the GetPipelineLocked memo.
inline bool PipelineMemoOn() { return Latch().pipeline_memo; }
// tw2de_renut_cpu_memos (2026-10-19, CPU proposals 2, 4, 8, 11): the render thread's per-draw lookups memoised.
inline bool CpuMemosOn() { return Latch().cpu_memos; }
// tw2de_renut_store_cards (2026-10-19, CPU proposal 1): cached vertex and index copies proven by the store cards
// (tools/store_cards.py) instead of a hash at every kick; on only when the generated code marks them.
inline bool StoreCardsOn() { return Latch().store_cards; }
// tw2de_renut_store_cards_verify (PC test): every copy the cards prove is hashed as well; a difference names a writer of
// guest memory that marks no card.
inline bool StoreCardsVerifyOn() { return Latch().store_cards_verify; }
void CountCards(uint64_t bytes, bool clean);
void CountCardsMissed(uint64_t bytes);
// tw2de (2026-10-19, render-thread proposal 1): texture checks answered by the cards (bytes not hashed), hashed,
// dynamic re-uploads not made, and (verify mode) textures changed under clean cards.
void CountTextureCards(uint64_t bytes, int what);
// tw2de_renut_capture_pool: draw captures from a pool (backend/queued.cpp).
inline bool CapturePoolOn() { return Latch().capture_pool && g_ab_off.load(std::memory_order_relaxed) != 5; }
// tw2de_renut_neon_swap (ARM): the vertex conversion's byte swaps 16 bytes at a time (render/vertex_format.cpp).
inline bool NeonSwapOn() { return Latch().neon_swap; }
// tw2de_renut_queue_notify_idle: a queued item wakes the render thread only while it waits (backend/render_thread.cpp).
inline bool QueueNotifyIdleOn() { return Latch().queue_notify_idle; }
// tw2de_renut_shared_dedupe: a draw whose SharedConstants equal the last upload's reuses it (render/draw.cpp), counted
// for the [renut] report.
inline bool SharedDedupeOn() { return Latch().shared_dedupe && g_ab_off.load(std::memory_order_relaxed) != 3; }
void CountSharedConstants(bool reused);

// tw2de_renut_exact_streams (package 27): Renut keeps converted copies of vertex streams and index ranges whose guest
// bytes held for a few flushes, and checks them on a background thread once every 4 frames, so a range the game
// rewrites can draw from its old copy for about 5 frames. With the key a copy is hashed whole on its first use after
// each kick (the point where the game may learn the GPU is done and rewrite the buffer; render/draw.cpp), as tw2de's
// renderer proves its persistent vertex blocks: a changed range is converted again before the draw. Not an
// enhancement but the exact rule: no master switch. Counted for the [renut] report: checks, bytes hashed, stale copies
// caught (and, with the key off, the ones Renut's background check found after the fact).
inline bool ExactStreamsOn() { return Latch().exact_streams && g_ab_off.load(std::memory_order_relaxed) != 6; }
void CountExactCheck(uint64_t bytes, bool stale, bool repeat_in_frame);
void CountKick();        // a KickOff reached the render thread (FlushVertexFillsLocked)
void CountDrawKind(bool depth_only, bool depth_only_plain, bool writes_nothing, bool partial_mask);  // package 28
void CountExactMemoHit(uint64_t bytes);  // a check answered by the interval memo (no bytes read)
void CountFenceQuery();  // the game asked whether a fence is done (BlockOnFence / IsFencePending)
void CountLateStale(uint64_t copies);

// tw2de_renut_memory_policy (package 27; on by default on the Switch and Android (batch 6)): Renut's memory limits are sized for a PC's
// gigabytes; NVK on the console gives about 1,280 MB of GPU memory budget. Not an enhancement (no master switch): the
// same picture, made to fit. Its parameters, each with Renut's own number when the policy is off:
//   - cold host textures (not bound for 120 frames) are released, and made again from guest memory if bound later,
//     when less than tw2de_renut_textures_reserve_mb of the budget is left or the bindless table is three quarters
//     full (render/textures.cpp); 0 when off. Never a texture bound since (the lists in flight are 2 frames), never
//     one the GPU wrote (tw2de_renut_keep_gpu_written); sa2-nx's rule, after its console glitches came from too little
//     eviction (a full descriptor table) and stale resolve memory, not from evicting;
//   - the converted-stream cache stops taking copies at tw2de_renut_stream_cache_mb (render/draw.cpp), and a copy no
//     draw read for tw2de_renut_stream_cache_idle_s goes;
//   - upload ring chunks a heavy frame added (a loading frame's texture uploads) are released after
//     tw2de_renut_upload_trim_frames frames without such a frame (render/upload_ring.cpp).
uint64_t TextureReserveBytes();
uint64_t StreamCacheMaxBytes(uint64_t renut_max);
uint64_t StreamCacheIdleFrames(uint64_t renut_frames);
uint32_t UploadTrimResets(uint32_t renut_resets, uint32_t frames_in_flight);
void CountReserveEviction(uint64_t textures);

// tw2de_renut_keep_gpu_written (package 27): a host texture the GPU wrote (a resolve destination) is never released by
// an eviction rule. Renut's resolves stay on the GPU (nothing is written back to guest memory), so such a texture made
// again from guest memory would hold whatever that memory holds: Renut's own backstop released them after 3,600 idle
// frames. The game freeing or reusing their memory still replaces them. Not an enhancement: no master switch.
inline bool KeepGpuWritten() { return Latch().keep_gpu_written; }
// tw2de_gpu_nvk_draw_contract under Renut's renderer (package 27; the Switch): NVK's per-draw paths (draw emission in
// one go, only the dirty cbuf slots and dynamic state groups, pipeline prefetch) and its dynamic descriptors by
// differences (masseffect_native_set4_differences: sets 5-7 are re-bound with new offsets every draw) are process-wide
// requests in NVK (nvk_switch_dibujo / nvk_switch_set4 in the linked Mesa, each exact and checked by its own guard).
// tw2de's renderer makes them; with Renut's renderer nobody did. Called once a frame from the render thread
// (requests, guards), every 10 s from the report (NVK's own figures), and before each pipeline bind (the prefetch hint).
void ControlNvkLocked();

// tw2de_gpu_bool_spec under Renut's renderer (package 27; Vulkan): the bools a draw's shaders test as specialization
// constants with the draw's values (tw2de_bool_spec.h in the translator, the key's bool words in render/pipeline.h). A
// combination not built yet draws with the generic pipeline while a prebuild worker builds it. In-run A/B target 7.
inline bool BoolSpecOn() { return Latch().bool_spec && g_ab_off.load(std::memory_order_relaxed) != 7; }
// tw2de_gpu_blend_skip under Renut's renderer (package 27; Vulkan): pixels the blend would not change are discarded
// (BlendSkipMode in render/pipeline.cpp, fnxf_xiii_lrBlendSkip in shader_common.h). In-run A/B target 8.
inline bool BlendSkipOn() { return Latch().blend_skip && g_ab_off.load(std::memory_order_relaxed) != 8; }
// tw2de_renut_alpha_to_mask_test (2026-10-18): alpha to coverage on a single-sample target drawn as an alpha test at 0.5.
inline bool AlphaToMaskTestOn() { return Latch().alpha_to_mask_test; }
// tw2de_renut_depth_words_stencil (2026-10-18): the depth resolve's words carry the stencil.
inline bool DepthWordsStencilOn() { return Latch().depth_words_stencil; }
// tw2de_renut_point_minmax_radius (2026-10-18): PA_SU_POINT_MINMAX read as radii (value / 8 is the diameter).
inline bool PointMinMaxRadiusOn() { return Latch().point_minmax_radius; }
// tw2de_renut_half_pixel_offset (2026-10-18): the viewport moved half a pixel for D3D9 pixel centres.
inline bool HalfPixelOffsetOn() { return Latch().half_pixel_offset; }
// tw2de_gpu_depth_only under Renut's renderer (package 28): depth-only draws without their pixel shader
// (DrawsWithoutPixelShader in render/draw.cpp). In-run A/B target 11. Counted for the [renut] report.
inline bool DepthOnlyOn() { return Latch().depth_only && g_ab_off.load(std::memory_order_relaxed) != 11; }
void CountDepthOnly();
// tw2de_gpu_output_trim under Renut's renderer (package 28; Vulkan): the colour channels a pipeline never uses are 0
// from the pixel shader's exits on (OutputTrimMask in render/pipeline.cpp, fnxf_xiii_lrTrim in shader_common.h). A/B 12.
inline bool OutputTrimOn() { return Latch().output_trim && g_ab_off.load(std::memory_order_relaxed) != 12; }
inline bool DiagTrimPoison() { return Latch().diag_trim_poison; }  // tw2de_renut_diag_trim_poison: its test
inline bool DiagGpuShadersOn() { return Latch().diag_gpu_shaders; }  // tw2de_renut_diag_gpu_shaders (package 28b): the GPU profile split by pixel shader
// tw2de_gpu_depth_words_view under Renut's renderer (package 28): textures over a depth resolve's memory sample its
// words texture through a view instead of a copy (WordsViewSlot in render/textures.cpp). In-run A/B target 13. Counted:
// binds of such a texture through the view or with the copy path.
inline bool DepthWordsViewOn() { return Latch().depth_words_view && g_ab_off.load(std::memory_order_relaxed) != 13; }
// tw2de_renut_record_worker's half of the in-run A/B (target 14), read when a command list is opened.
bool RecordWorkerAbOn();
void CountDepthWords(bool viewed);
// tw2de_deko3d_draw_resolves (2026-10-18): colour resolves drawn instead of copied on deko3d.
inline bool DrawResolvesOn() { return Latch().draw_resolves; }
// 2026-10-18, a census: binds of a depth resolve's float (R32F) target, not its words.
void CountDepthFloatSampled();
// tw2de_deko3d_depth_compression / tw2de_deko3d_zcull (2026-10-18): read before the deko3d device is made.
bool Deko3DDepthCompressionOn();
bool Deko3DZcullOn();
// tw2de_deko3d_barrier_merge / _lean (2026-10-19, GPU): fewer pipeline drains and texture cache invalidations.
bool Deko3DBarrierMergeOn();
bool Deko3DBarrierLeanOn();
// tw2de_deko3d_alpha_spec (2026-10-18): the alpha test's function in the pipeline key (constant 903).
inline bool AlphaSpecOn() { return Latch().alpha_spec; }
// tw2de_deko3d_tess_spec / tw2de_deko3d_vs_outputs (2026-10-18): constants 904 and 905 of the deko3d shaders.
inline bool TessSpecOn() { return Latch().tess_spec; }
bool Deko3DVsOutputsOn();
// tw2de_deko3d_uam_prmt (2026-10-18): uam's PRMT pass, and the DKSH cache file that goes with it.
bool Deko3DUamPrmtOn();
// tw2de_deko3d_early_hoist: constant 907 of the deko3d GLSL (tools/deko3d_glsl_opt.py earlyhoist) left at 1.
bool EarlyHoistOn();
// tw2de_deko3d_txq_constants / tw2de_deko3d_txq_verify (2026-10-19, GPU): constant 908 of the deko3d GLSL
// (tools/deko3d_glsl_opt.py txq): 1 the texture size buffer (default), 0 the texture query, 2 both and magenta where
// they differ.
uint32_t TxqMode();
// tw2de_renut_stall_present (2026-10-19): the overlay pump re-presents the last front buffer while the guest stalls.
bool StallPresentOn();
// tw2de_deko3d_early_z (2026-10-19, GPU): constant 909 for draws that write neither depth nor stencil.
bool EarlyZOn();
// tw2de_deko3d_gpr32 (2026-10-19, GPU A/B): constant 910 (the fur family compiled with 32 GPRs at most).
bool Gpr32On();
// tw2de_deko3d_light_branch (2026-10-20, GPU A/B): constant 911 (the listed lit shaders' lights in branches on their
// attenuation test, tools/deko3d_glsl_opt.py lightbranch).
bool LightBranchOn();
// tw2de (2026-11-12, tw2de_deko3d_word_fx_spec): constant 914 (render/pipeline.cpp, shader_common_glsl.h).
bool WordFxSpecOn();
// tw2de_deko3d_skin_once (2026-10-20, GPU A/B): constant 913 (the fur's vertex shaders skin once a frame,
// tools/deko3d_glsl_opt.py skinonce; render/draw.cpp FurSkinLocked). CountSkinOnce: 0 wrote, 1 read, 2 plain, 3 no room.
bool SkinOnceOn();
// tw2de_deko3d_eager_kicks (2026-10-20, input latency A/B): kick lists of 100 draws, up to 6 a frame, each submitted at
// its own kick (backend/video.cpp KickLocked); false in the off half of the in-run A/B (target 18).
bool EagerKicksOn();
void CountSkinOnce(uint32_t kind);
// 2026-10-20: a texture bind whose fetch constant has an exponent adjust (not applied by Renut).
void CountExpAdjust(int adjust);
// tw2de (2026-12-20): the guest address of the movie's frame texture, the one whose bytes hash to zero at every
// bind. Set by the bind path (render/textures.cpp) when it samples an exponent-adjusted fetch and finds no
// non-zero byte; read by the draw hooks, which drop a quad that samples exactly it. 0 when none is known.
void NoteEmptyMovieTexture(uint32_t va);
// tw2de (2026-12-20): the last ten operations of the frame (C clear, D draw, R resolve), so a Swap can say what ran
// just before it. The 04:57 run clears 133,860 times over 4,801 presents, and the log cannot say whether a clear is
// the last thing in a frame - which would wipe it.
void NoteFrameOp(char kind, uint32_t a, uint32_t b);
// tw2de (2026-12-20): the viewport and scissor the last draw was set up with, printed once a second. A degenerate one
// clips every draw and leaves the frame as the clear left it: black, with the draws counted and the front buffer
// GPU-written.
void NoteDrawViewport(float x, float y, float w, float h, int32_t sl, int32_t st, int32_t sr, int32_t sb);
// tw2de (2026-12-20): the float-constant register the last draw's shader actually reads, not c0 by assumption. The
// draw path passes the shader's used-register count, how many of the registers it reads are non-zero, the first one it
// reads, and that register's four words. A shader that reads none closes the question: c0 being zero then means
// nothing. A shader that reads registers and finds all of them zero is the one that transforms nothing (vertex side)
// or multiplies its sample to black (pixel side).
void NoteDrawVsConstants(uint32_t shader_hash, int32_t first_reg, uint32_t used_count, uint32_t nonzero_count,
                         const float* four);
void VsConstantsText(char* out, size_t n);
// tw2de (2026-12-20): the same for the pixel shader.
void NoteDrawPsConstants(uint32_t shader_hash, int32_t first_reg, uint32_t used_count, uint32_t nonzero_count,
                         const float* four);
void PsConstantsText(char* out, size_t n);
// tw2de diagnostic: per-shader constant state + colour clears (scene shaders, not just composite).
void NoteColourClear(const float rgba[4], uint32_t width, uint32_t height);
void DrawShadersText(char* out, size_t n);
// tw2de (2026-12-20): how many of the 256 pixel-constant registers hold a non-zero word. With it, "the shader's
// registers are zero" separates into two different facts: the guest wrote pixel constants and these are not the
// ones it wrote, or the guest wrote none at all and the constant path is not losing anything.
void NotePsImageNonzero(uint32_t nonzero);
void ViewportText(char* out, size_t n);
void FrameOpsText(char* out, size_t n);
uint32_t EmptyMovieTexture();
// tw2de (2026-12-22): every texture object the bind path has resolved over the movie's data, up to eight. The empty
// name above only exists while the surface samples as zero, so a run whose first bind already carries the decoded
// picture has no name to match - and then the draw probe below cannot say whether the movie was drawn at all. This
// table is filled by the bind path on every movie bind, whatever the bytes say.
void NoteMovieTextureVa(uint32_t va);
int MovieTextureVas(uint32_t* out, int max);
// tw2de (2026-12-22): what the port knows about a texture it has bound, so a draw can say whether the picture it
// samples has ever been written. A UI atlas that is sampled but never resolved into and never uploaded draws as
// nothing under alpha blending, which on the screen looks exactly like a menu with no buttons at all.
struct TextureBoundFacts {
  uint32_t va = 0;
  uint32_t data = 0;
  uint32_t nonzero = 0;   // non-zero bytes among the samples taken at the bind
  uint32_t samples = 0;
  uint64_t resolves = 0;      // resolves into it (the port's count)
  uint64_t written_frame = 0; // the frame a resolve last wrote it
  bool uploaded = false;      // the port has uploaded guest bytes into it
  bool gpu_written = false;   // its content comes from a resolve, not from guest memory
};
// tw2de (2026-12-22): the blend, colour write mask and depth control of the last draw, and how many colour targets it
// had, for the once-a-second line.
void NoteDrawState(uint32_t blend_control, uint32_t color_mask, uint32_t depth_control, uint32_t color_count);
// tw2de (2026-12-22): whether the vertex streams a draw binds hold the guest's bytes or a zero-filled buffer. A stream
// the guest never declared, or one whose vertex count came back 0, is uploaded as zeros: every vertex at the origin,
// every triangle degenerate, and nothing on screen while the draw counters climb.
void NoteStreamFill(bool has_data, uint32_t count, uint32_t stride, uint32_t guest_vertices, uint32_t host_stride,
                    bool fills);
bool StreamFillSnapshot(uint32_t* filled, uint32_t* unfilled, bool* last_has_data, uint32_t* last_count,
                        uint32_t* last_stride, uint32_t* last_guest_vertices, uint32_t* last_host_stride);
bool DrawStateSnapshot(uint32_t* blend_control, uint32_t* color_mask, uint32_t* depth_control, uint32_t* color_count);

void NoteTextureBound(uint32_t va, uint32_t data, uint32_t nonzero, uint32_t samples, uint64_t resolves,
                      uint64_t written_frame, bool uploaded, bool gpu_written);
bool TextureBoundFactsFor(uint32_t va, TextureBoundFacts* out);
// tw2de (2026-12-20): a ticket for the movie surface's events (the fill, the upload into the resolved texture, the
// resolve target's registration, the draw that binds it), so a log says what ran in which order inside a frame.
uint64_t NoteMovieOrder();
// tw2de (2026-12-21): the guest's own frame drew the decoded movie. The bind path calls this when it uploads a decoded
// picture into the texture a draw is sampling, which is the game drawing the movie itself rather than the port covering
// the frame with a texture of its own. The present path reads the stamp: while it moves, the frame the game drew is the
// one to show, because the game's menus, texts and buttons are in that frame and a port-side picture would hide them.
void NoteGuestMovieDraw();
uint64_t GuestMovieDrawStamp();
// A write that missed an entry of the same shader and size: bit 0 vertex data, 1 bone data, 2 indices, 3 first
// vertex, 4 shared constants differed.
void CountSkinMiss(uint32_t fields);
// tw2de_renut_diag_null_ps (2026-10-20, diagnostic): constant 912 (the fur family discards at once).
bool NullPsOn();
// tw2de_renut_device_swizzle (2026-10-20, the colour flash): textures sampled through the device fetch constant's
// swizzle, not their header's.
bool DeviceSwizzleOn();
// tw2de_deko3d_latency_trim (2026-10-20, input latency): hold the render thread after a present until the GPU has
// finished all but the frame's last part (backend/video.cpp).
bool LatencyTrimOn();
// Counts a bind through the device's swizzle in frame 'frame' (the periodic report's "[flash] device swizzle" line).
void CountDeviceSwizzle(uint32_t frame);
// Counts a bind whose texture header describes the same data as the device fetch constant but differs in the
// masked dwords set in 'dwords' (bit i = dword i): the "[flash] header vs device" line.
void CountHeaderDescDiffer(uint32_t dwords);
// tw2de_renut_fur_shells (2026-10-20, NOT exact): 1 every fur shell drawn; N every Nth of a mesh's run of shells.
uint32_t FurShellEvery();
// tw2de_renut_portrait_fur_shells: the same for targets of 128 x 128 or less (the dialogue portrait).
uint32_t PortraitFurShellEvery();
void CountFurShell(bool drawn);
// uam's tw2de flags (tw2de_deko3d_uam_prmt, tw2de_deko3d_uam_gvn, tw2de_deko3d_uam_uniform_branches,
// tw2de_deko3d_uam_wide_rows); 1471 by default.
unsigned Deko3DUamFlags();
// tw2de_background_compile_core / tw2de_deko3d_compile_priority (2026-10-18): the uam thread's core and priority.
int Deko3DCompileCore();
int Deko3DCompilePriority();
void CountDrawnResolve();
// 2026-10-20 (the Renut CPU port from sa2-nx): where the render thread's draws come from: 0 immediate (a whole device
// copy queued by the game thread), 1 replayed from a recorded command buffer (device deltas).
void CountDrawSource(int source);
// tw2de_renut_resolve_skip (2026-10-19): a resolve whose source and destination are as at the same resolve before is
// not done again (render/draw.cpp ResolveStateLocked); counted per kind.
inline bool ResolveSkipOn() { return Latch().resolve_skip; }
// Build 621: the census asks for a shader-store export; the saver thread in
// tw2de_renut_tuning.cpp is the only thread that ever copies the store to
// Download during the run (the render thread used to, holding State().mutex).
void RequestShaderStoreExport();
// tw2de_renut_depth_words_lazy (2026-10-19): depth resolve words only where read; counted 0 a resolve without them,
// 1 written late, 2 read stale (the source had changed).
inline bool DepthWordsLazyOn() { return Latch().depth_words_lazy; }
void CountLazyWords(int what);
// 2026-10-20: a draw's fetch data checked for the 16-byte alignment the aw4 shader pass relies on.
void CountFetchAlignment(bool aligned);
// tw2de_deko3d_depth_handover (2026-10-19, GPU): depth resolves left in their target's image (render/draw.cpp, "Depth
// hand-over"). Counted: 0 resolves handed over, 1 binds of a target's image, 2 images taken at a whole clear,
// 3 resolves done after all (the target bound or gone, or the destination needed in its texture), 4 of them from a
// taken image, 5 contents lost (none expected).
inline bool DepthHandOverOn() { return Latch().depth_handover; }
// tw2de_deko3d_depth24 (2026-10-19, GPU): D24S8 depth targets as 24-bit unorm (render/format.cpp).
inline bool Depth24On() { return Latch().depth24; }
// tw2de_deko3d_push_constants (2026-10-19, render-thread proposals 2 and 5): the float constants and SharedConstants
// pushed into fixed uniform buffers by what changed (render/draw.cpp, "Pushed constants"); _verify checks the model.
inline bool PushConstantsOn() { return Latch().push_constants; }
// tw2de_deko3d_kick_submit (2026-10-19, input latency): a frame's command lists are submitted at the game's kicks, not
// only at the present; tw2de_deko3d_ring_cleaner (render-thread proposal 23): the upload ring cleaned by another core.
inline bool KickSubmitOn() { return Latch().kick_submit; }
// tw2de_late_input (2026-10-19, input latency): backend/render_thread.cpp.
inline bool LateInputOn() { return Latch().late_input; }
inline bool RingCleanerOn() { return Latch().ring_cleaner; }
void CountKickSubmit(int what);
inline bool PushConstantsVerifyOn() { return Latch().push_constants_verify; }
void CountPushedConstants(uint64_t bytes, int what);
// tw2de (2026-10-19, render-thread proposal 23): upload ring bytes cleaned at the submits.
void CountRingPublished(uint64_t bytes);
void CountHandOver(int what);
void CountSkippedResolve(bool depth);
// tw2de_renut_cache_save_quiet (package 28): a pipeline was built (render/pipeline.cpp Build, any thread).
void NotePipelineBuilt();
// tw2de_gpu_tess_grid under Renut's renderer (package 27): tessellated draws indexed by grid vertex, so the vertex
// shader runs once per grid vertex instead of once per triangle corner (TessellationGridFor in render/draw.cpp). In-run
// A/B target 9. Counted: corners drawn and grid vertices, for the [renut] report.
inline bool TessGridOn() { return Latch().tess_grid && g_ab_off.load(std::memory_order_relaxed) != 9; }
void CountTessGrid(uint64_t corners, uint64_t vertices);
enum class BoolSpecEvent { kDraw, kGeneric, kBuilt };
void CountBoolSpec(BoolSpecEvent event);
void ReportNvk();
void BeforePipelineBind(plume::RenderPipeline *pipeline);
// tw2de_renut_diag_poison_slots (a test): a descriptor slot given back points at a magenta texture instead of the null
// one, so a draw that still samples a released texture shows magenta in the captures (backend/video.cpp).
inline bool PoisonSlotsOn() { return Latch().poison_slots; }
int DiagBuildDelayMs();
uint32_t ResolveTraceSeq();  // tw2de (2026-10-28): changes at every traced frame's start (a frame dump each)
void ResolveTraceFrameStart();  // tw2de_renut_diag_resolve_trace: the render thread's frame boundary
// TW2 (2026-11-12): a frame dump of the frame starting now (render thread, queued in order: the black frames' refresh
// frame, cpu/tw2de_diag_render.cpp), when tw2de_frame_dump is on and no dump runs.
void StartFrameDumpNow();
// TW2 (2026-11-15, tw2de_diag_drs_dump): a frame dump of the frame whose boundary is being handled (asked before
// ResolveTraceFrameStart in the same boundary: render/dynamic_resolution.cpp), when tw2de_frame_dump is on and no
// dump runs.
void RequestFrameDump();
// tw2de (2026-10-19, render-thread proposal 22): inline (read per resolve, per bind and per target change).
extern std::atomic<bool> g_trace_frame;
inline bool ResolveTraceOn() { return g_trace_frame.load(std::memory_order_relaxed); }  // this frame is traced  // tw2de_renut_diag_build_delay_ms (a test): a wait before every pipeline build

// Around the plume device (backend/video.cpp): before it is created, after, and at shutdown once the prebuild has
// stopped and the queue is idle.
void BeforeDeviceCreated();
void OnDeviceCreated(plume::RenderDevice *device);
void BeforeDeviceDestroyed();
// tw2de (2026-12-08): pipeline layouts made and released at once, each with one more ingredient than the last
// (nothing, a push constant range, one plain set, three plain sets, one bindless set, two, three), so a fault inside
// vkCreatePipelineLayout names the ingredient it cannot take instead of the layout it was building. 'full' runs the
// whole series; without it, the ones that bracket it. Android only; a no-op elsewhere.
void ProbePipelineLayouts(plume::RenderDevice *device, const char *stage, bool full);

// The report and the in-run A/B (tw2de_renut_ab_target, tw2de_renut_ab_s), fed by renut_engine/perf/frame_stats.cpp:
// every 10 s one "[renut]" line (game frames, the render thread's busy time and the GPU's time per frame); with a
// target, its part switched off and on every tw2de_renut_ab_s seconds and the two halves' figures in a
// "[renut A/B]" line. Targets: 1 precise barriers, 2 the render thread's pin to tw2de_ring_core (the Switch),
// 3 SharedConstants reuse, 4 the push constant skip, 5 the capture pool, 6 tw2de_renut_exact_streams (its cost).
void StatsGameFrame();                     // a D3DDevice_Swap (game thread)
void StatsRenderThreadFrame(double busy_ms);  // the render thread's frame (render thread)
void StatsGpuFrame(double ms);             // a frame's GPU time

// tw2de_renut_pmull_hash: chosen once, before the renderer's first draw (BeforeDeviceCreated), after a self-test.
extern bool g_pmull_hash;
uint64_t PmullHash(const void *data, size_t size, uint64_t seed);

// The content hash of guest data: only ever compared with hashes this function made in the same session.
inline uint64_t ContentHash64(const void *data, size_t size, uint64_t seed = 0) {
  if (g_pmull_hash)
    return PmullHash(data, size, seed);
  return XXH3_64bits_withSeed(data, size, seed);
}

}  // namespace tw2de::renut_gpu
