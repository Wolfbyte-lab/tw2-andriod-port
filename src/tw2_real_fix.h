// Real fixes after build 572 (2026-12-25): pure decisions for
// (a) async IO completion repair, (b) shader/pipeline cache
// persistence, (c) guest thread pacing. Header-only and
// dependency-free so the host harness (F37) proves the exact logic
// the device paths call: tw2_import_overrides.cpp (a),
// plume_vulkan_tw2de_ext.cpp + tw2de_renut_tuning.cpp +
// shader_store.cpp (b), tw2de_spin_waits.cpp +
// tw2_import_overrides.cpp (c).
//
// 572 evidence: ~5.8 fps median (26-28 swaps/5 s), 64 guest threads
// with 1-4 running at ~90% of one core, the busiest thread in
// __fuse_request_send in 18/33 alive samples, "shader store opened:
// 0 shaders" + "pipeline cache tag mismatch" at start, and no
// pipeline-cache save line in a 580 s run. Code inspection convicted:
//  * the pipeline-cache tag folded the translator stamp, so every
//    build touching a translator input discarded the driver cache,
//    although VkPipelineCache entries are keyed by the pipeline
//    state + SPIR-V and the driver validates its own header/UUID:
//    stale entries simply miss, they cannot be wrong;
//  * savePipelineCache truncated the cache file in place, so a kill
//    mid-save left a torn file the next run discarded;
//  * the shader store only flushed on the next Add (8 MB / 30 s),
//    so a menu run that translated <8 MB in <30 s and then stopped
//    adding shaders never wrote its batch to disk at all, and
//    BeforeDeviceDestroyed never synced it on the Vulkan path;
//  * the job-wait spin yielded forever with no backoff, so a waiter
//    could burn the core the IO/render threads needed.
#pragma once

#include <cstdint>
#include <cstring>

namespace tw2_real_fix {

// ---- (a) Async IO completion ---------------------------------------
// Xbox NtReadFile/NtWriteFile: r3 handle, r4 event, r5 ApcRoutine,
// r6 ApcContext, r7 IoStatusBlock, r8 buffer, r9 length, r10 offset*.
// The wrapper stamps the status block STATUS_PENDING before the SDK
// call (the async contract: a polling guest must not read a stale
// success from the previous request on the same block). Afterwards:
//  * status block written by the SDK: completion is the SDK's, done;
//  * result STATUS_PENDING and block still pending: genuinely in
//    flight, done;
//  * result final but block still carries our pending stamp: the SDK
//    completed the IO without completing the block (the streaming
//    stall shape: the guest polls the block forever). Repair it:
//    status = result, information = length on success (a short read
//    at EOF returns STATUS_END_OF_FILE, not success), 0 on error,
//    and signal the event if one was handed in (a second signal of
//    an already-signalled event is harmless).
constexpr uint32_t kStatusPending = 0x00000103u;
constexpr uint32_t kStatusSuccess = 0u;
constexpr uint32_t kStatusEndOfFile = 0xC0000011u;

struct IoCompletion {
  bool repair_block = false;
  uint32_t status = 0;
  uint32_t information = 0;
  bool signal_event = false;
  // F38: the guest handed in an ApcRoutine and the SDK completed the IO
  // without completing the block, so it almost certainly queued no APC
  // either. The wrapper repairs block+event but cannot queue a guest APC
  // safely; this flag makes the repair log name that gap, because a guest
  // waiting alertable for the APC would still stall after the repair.
  bool apc_unqueued = false;
};

inline IoCompletion DecideIoCompletion(uint32_t result,
                                       uint32_t block_status_after,
                                       uint32_t length, bool has_event,
                                       bool has_block, bool has_apc = false) {
  IoCompletion out;
  if (!has_block)
    return out;
  if (block_status_after != kStatusPending)
    return out;  // the SDK completed the block itself
  if (result == kStatusPending)
    return out;  // still in flight; completion comes later
  out.repair_block = true;
  out.status = result;
  out.information = result == kStatusSuccess ? length : 0;
  out.signal_event = has_event;
  out.apc_unqueued = has_apc;
  return out;
}

// F39: what an APC-bearing completion actually proves. F38 flagged
// only the repair leg; the other legs were silent, so a log could not
// distinguish "SDK completed block+event but dropped the APC" (guest
// alertable-waiting forever, block looks healthy) from "APC delivered".
// Classify every APC-bearing call so the wrapper logs the leg, capped:
//  * kStillPending: result and block both pending; APC may still come.
//  * kBlockCompleted: SDK wrote a final block status; whether it also
//    queued the APC is unknown from here -- the alertable-wait entry
//    log is the other half of that evidence.
//  * kRepairUnqueued: SDK left our pending stamp; repair fixes
//    block+event, APC almost certainly never queued (F38).
enum class ApcEvidence { kNone, kStillPending, kBlockCompleted, kRepairUnqueued };

inline ApcEvidence ClassifyApcCompletion(uint32_t result,
                                         uint32_t block_status_after,
                                         bool has_apc, bool has_block) {
  if (!has_apc || !has_block)
    return ApcEvidence::kNone;
  if (block_status_after != kStatusPending)
    return ApcEvidence::kBlockCompleted;
  if (result == kStatusPending)
    return ApcEvidence::kStillPending;
  return ApcEvidence::kRepairUnqueued;
}

inline const char *ApcEvidenceName(ApcEvidence e) {
  switch (e) {
    case ApcEvidence::kStillPending: return "still-pending";
    case ApcEvidence::kBlockCompleted: return "block-completed-apc-unknown";
    case ApcEvidence::kRepairUnqueued: return "repair-apc-not-queued";
    case ApcEvidence::kNone: return "none";
  }
  return "none";
}

// ---- (a3) XAM overlapped completion (F45) ---------------------------
// Save/profile/content XAM async (XamEnumerate, XamContentDelete/Close,
// XamContentGetDeviceState, XamUserRead/WriteProfileSettings,
// XamShowDeviceSelectorUI/MessageBoxUI, XamContentCreate): the guest
// hands an XAM_OVERLAPPED (rex/system/xio.h: result +0, length +4,
// context +8, event +12, completion_routine +16, completion_context
// +20, extended_error +24 -- NOT the Win32 layout, and the pending
// marker is ERROR_IO_PENDING 997, not STATUS_PENDING 0x103). Contract
// (Xenia pattern): overlapped non-null => return 997 and complete the
// block immediately or deferred (result word + event signal +
// completion routine); overlapped null => synchronous final return.
// Early validation errors return final with the block untouched.
//
// Before F45 the trace pass only logged at return, guessed the
// overlapped was whichever watched arg, read hEvent at the wrong word
// (+16 is the completion routine), and never looked at the block
// again: a pending-forever completion and a completed one produced
// the same log, and F39's decisive-evidence plan (InternalLow stuck
// 0x103 via XGetOverlappedResult) could never fire -- wrong constant,
// and the guest does not import XGetOverlappedResult at all (578
// direct-call census). Two of the async imports also carry the
// overlapped as the 9th argument, on the guest stack
// (XamUserReadProfileSettings, XamShowMessageBoxUI), where the r3-r10
// trace never saw it.
//
// Fix shape mirrors F37 IO: stamp result=997 before the SDK call (a
// reused block must not read as the previous op's success, and the
// stamp makes "SDK wrote the block" decidable), then classify:
//  * return 997, block 997: deferred pending; register and watch for
//    the transition (piggyback checks, still-pending age lines).
//  * return 997, block final: immediate completion, contract kept.
//  * return final, block final: SDK completed the block itself.
//  * return final, block still our stamp: SDK finished (or stubbed)
//    without completing the block. Repair the result word. Signal
//    the event only on a success return: on console a successful
//    async op returns 997, so a guest waiting unconditionally on the
//    event is correctly written and would park forever on a stub's
//    synchronous 0; a final error is an immediate failure the guest
//    must read from the return value, and signalling there would
//    leave a stale signal for the next op reusing the event.
//    A completion_routine is never called from here (guest callback
//    delivery needs APC machinery; F39/F42 evidence-first) -- the
//    repair log names it unqueued instead.
constexpr uint32_t kXamErrorIoPending = 997u;     // ERROR_IO_PENDING
constexpr uint32_t kXamErrorIoIncomplete = 996u;  // ERROR_IO_INCOMPLETE
constexpr uint32_t kXamOverlappedResultOffset = 0;
constexpr uint32_t kXamOverlappedLengthOffset = 4;
constexpr uint32_t kXamOverlappedEventOffset = 12;
constexpr uint32_t kXamOverlappedRoutineOffset = 16;
constexpr uint32_t kXamOverlappedRoutineContextOffset = 20;
constexpr uint32_t kXamOverlappedExtendedErrorOffset = 24;

enum class XamCompletion {
  kNoOverlapped,       // synchronous call shape, nothing to complete
  kPendingDeferred,    // return 997, block pending: completion owed
  kCompletedImmediate, // return 997, block final: SDK completed it
  kCompletedBySdk,     // return final, block written by the SDK
  kRepairFinal,        // return final, block still stamped: repair it
};

inline XamCompletion ClassifyXamCompletion(bool has_overlapped,
                                           uint32_t return_result,
                                           uint32_t block_result_after) {
  if (!has_overlapped)
    return XamCompletion::kNoOverlapped;
  if (return_result == kXamErrorIoPending)
    return block_result_after == kXamErrorIoPending
               ? XamCompletion::kPendingDeferred
               : XamCompletion::kCompletedImmediate;
  return block_result_after == kXamErrorIoPending
             ? XamCompletion::kRepairFinal
             : XamCompletion::kCompletedBySdk;
}

inline const char *XamCompletionName(XamCompletion c) {
  switch (c) {
    case XamCompletion::kNoOverlapped: return "sync-no-overlapped";
    case XamCompletion::kPendingDeferred: return "pending-deferred";
    case XamCompletion::kCompletedImmediate: return "completed-immediate";
    case XamCompletion::kCompletedBySdk: return "completed-by-sdk";
    case XamCompletion::kRepairFinal: return "repair-final";
  }
  return "unknown";
}

// Event signal on the repair leg: success only (see above).
inline bool XamRepairSignalsEvent(uint32_t return_result, uint32_t event) {
  return return_result == 0 && event != 0;
}

// Guest stack argument slot for argument index >= 8 (r3-r10 carry
// 0-7): 8-byte slots, the 32-bit value at r1 + 0x54 + (index-8)*8
// (rex/ppc/function.h GetIntegerArgumentValue). Index 8 is the
// overlapped of XamUserReadProfileSettings / XamShowMessageBoxUI.
inline uint32_t XamStackArgOffset(uint32_t arg_index) {
  return 0x54u + (arg_index - 8u) * 8u;
}

// Still-pending age lines for a registered deferred completion:
// first at 5 s (a dialog/device op may legitimately take seconds),
// then every 30 s, so a pending-forever block is named with its age
// without flooding the log. last_said_age_ms < 0 means never said.
inline bool XamPendingShouldLog(int64_t age_ms, int64_t last_said_age_ms) {
  if (age_ms < 5000)
    return false;
  if (last_said_age_ms < 0)
    return true;
  return age_ms - last_said_age_ms >= 30000;
}

// ---- (a2) ExCreateThread caller-frame safety (F42) ------------------
// The override (still table-only; direct rewrite NOT enabled) forces
// X_CREATE_SUSPENDED so it can lower the new thread's r1 by a caller
// frame before resuming it. Forcing suspended is only safe when a
// resume path is guaranteed: F39 required a usable pThreadId, but
// base==nullptr or a tid written as 0 still left the thread suspended
// forever ("resuming nothing") -- a hang worse than no frame. The
// handle out-param is a second, independent lookup path (object table
// LookupObject<XThread> is type-checked), so the dance may run when
// either out-param is readable through a non-null base, and must not
// run otherwise: the call then forwards exactly as the guest made it.
// A guest-suspended thread (flags&1) is framed but never resumed here.
struct ThreadFrameDecision {
  bool can_frame;
  bool resume_after;
};

inline ThreadFrameDecision DecideThreadFrame(bool base_ok, uint32_t out_ptr,
                                             uint32_t id_ptr, uint32_t flags) {
  const bool can_frame = base_ok && (out_ptr >= 0x1000u || id_ptr >= 0x1000u);
  return {can_frame, can_frame && (flags & 0x1u) == 0};
}

// Frame taken from the top of the new stack: never out of the guest's
// 0x4000 minimum, never more than the 0x2000 caller frame the host
// threads reserve. stack_need is the (possibly raised) request; the
// runtime floors at 0x4000 and may cap at a module default, so this is
// an upper bound -- the caller also checks r1 is in the stack range.
inline uint32_t ThreadFrameBytes(uint32_t stack_need) {
  const uint32_t stack_bytes = stack_need < 0x4000u ? 0x4000u : stack_need;
  const uint32_t spare = stack_bytes - 0x4000u;
  return spare > 0x2000u ? 0x2000u : spare;
}

// A read/write that took this long on the issuing guest thread is
// worth one capped log line: FUSE on the game folder is the 572
// streaming cost, and the digest must name it.
constexpr int64_t kSlowIoMs = 20;
inline bool IsSlowIo(int64_t elapsed_ms) { return elapsed_ms >= kSlowIoMs; }

// ---- (b) Cache persistence -----------------------------------------
// The pipeline-cache tag no longer folds the translator stamp (see
// header note). One constant tag; a legacy sidecar ("renut|layout
// ...|translator ...") is adopted once so the warm cache already on
// the phone survives the upgrade, then rewritten under the new tag
// at the next save. Anything else is a foreign/corrupt sidecar.
inline const char *PipelineCacheTag() { return "renut|pipeline-cache-v2"; }

inline bool AcceptPipelineCacheSidecar(const char *sidecar, size_t len) {
  if (sidecar == nullptr || len == 0)
    return false;
  const char *tag = PipelineCacheTag();
  const size_t tag_len = std::strlen(tag);
  if (len == tag_len && std::memcmp(sidecar, tag, len) == 0)
    return true;
  static constexpr char kLegacy[] = "renut|layout ";
  return len > sizeof(kLegacy) - 1 &&
         std::memcmp(sidecar, kLegacy, sizeof(kLegacy) - 1) == 0;
}

// Pipeline-cache save cadence: first save after 10 s quiet (a kill
// after the menu still leaves a warm cache), then at most once a
// minute while builds keep coming (the old rule waited for 15 s
// quiet or 5 min, so a loading run that kept building pipelines
// saved nothing for minutes), nothing when nothing was built.
struct PipelineSaveInput {
  uint64_t builds = 0;
  uint64_t saved_builds = 0;
  int64_t now_ms = 0;
  int64_t last_save_ms = 0;
  int64_t last_build_ms = 0;
  bool first_save = false;
};

inline bool PipelineSaveDue(const PipelineSaveInput &in) {
  if (in.builds == in.saved_builds)
    return false;
  const int64_t since_build = in.now_ms - in.last_build_ms;
  if (in.first_save && since_build >= 10000)
    return true;
  return in.now_ms - in.last_save_ms >= 60000;
}

// Shader-store batch flush: 8 MB or 30 s old (the old rule, checked
// only on Add), OR idle: no append for 5 s. The idle leg is the
// fix: translation that stops (menu reached) flushes within ~5 s
// of the last shader instead of waiting for a next Add that may
// never come. Checked periodically by the saver thread.
struct ShaderStoreSyncInput {
  uint64_t pending_bytes = 0;
  uint64_t unsynced_records = 0;
  int64_t now_ms = 0;
  int64_t batch_started_ms = 0;
  int64_t last_append_ms = 0;
};

inline bool ShaderStoreSyncDue(const ShaderStoreSyncInput &in) {
  if (in.unsynced_records == 0 || in.pending_bytes == 0)
    return false;
  if (in.pending_bytes >= (8ull << 20))
    return true;
  if (in.now_ms - in.batch_started_ms >= 30000)
    return true;
  return in.now_ms - in.last_append_ms >= 5000;
}

// ---- (c) Guest thread pacing ---------------------------------------
// Spin-wait backoff: the first spins are free (the counter usually
// moves), then yields, then short sleeps that grow to a 200 us cap.
// A waiter that only yields can still burn a whole core when no
// same-priority thread is runnable on it (572: ~90% of one core,
// 1-4 of 64 threads running); sleeping hands the core to the IO,
// render and job threads that move the counter.
enum class SpinAction { kSpin, kYield, kSleep };

inline SpinAction SpinWaitAction(uint32_t spins) {
  if (spins < 16)
    return SpinAction::kSpin;
  if (spins < 64)
    return SpinAction::kYield;
  return SpinAction::kSleep;
}

inline uint32_t SpinSleepUs(uint32_t spins) {
  if (spins < 64)
    return 0;
  // 50 us doubling every 64 sleeps, capped at 200 us: far below a
  // frame, far above a yield that returns immediately.
  uint32_t shift = (spins - 64) / 64;
  if (shift > 2)
    shift = 2;
  return 50u << shift;
}

// NtYieldExecution pacing: a guest thread yielding in a tight loop
// (polling a flag the IO thread sets) gets a 100 us sleep once it
// yields more than 1000 times inside 10 ms; normal yields pass
// through untouched. Pure rate decision; the caller keeps the
// per-thread window.
struct YieldWindow {
  int64_t window_start_ms = 0;
  uint32_t yields_in_window = 0;
};

inline bool YieldShouldSleep(YieldWindow &w, int64_t now_ms) {
  if (now_ms - w.window_start_ms >= 10) {
    w.window_start_ms = now_ms;
    w.yields_in_window = 0;
  }
  return ++w.yields_in_window > 1000;
}
constexpr uint32_t kYieldSleepUs = 100;

// work690-cpu: job-help empty-claim streak with time decay. The
// streak prices how long THIS wait has been empty; a gap over
// 5 ms since the last empty claim means the previous wait ended
// (batch done, thread went on to other work) and this empty claim
// starts a new one at 1 (yield, no sleep). Capped so a long wait
// cannot overflow the counter; SpinSleepUs already caps at
// 200 us from streak 192 up, so the cap changes no sleep.
inline uint32_t JobHelpNextStreak(uint32_t streak, int64_t gap_us) {
  if (gap_us > 5000)
    return 1;
  return streak >= 512 ? 512 : streak + 1;
}

}  // namespace tw2_real_fix
