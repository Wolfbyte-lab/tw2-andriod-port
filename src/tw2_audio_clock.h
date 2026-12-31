// tw2de (2026-12-25, loading stall): the virtual audio clock + movie-stall
// decision, as pure logic the host harness can prove (F34).
//
// Build 572 evidence: tw2-audio-off.txt present, so RegisterClient refused
// every render-driver client and the guest audio mixer callback was never
// pumped. intro.usm then demuxed '@SFA' audio chunks at ~3,300/s for 63 s
// with '@SFV' frozen at 305 / pictures at 297: CRI pacing is tied to an
// audio clock that never advances, so the demuxer spins on audio and no
// video chunk is ever reached. The same shape at prolog_loop (pictures
// stop, then zero file opens for 446 s) gates New Game loading.
//
// This port has no audio output device in any mode: SubmitFrame drops the
// samples. "Audio off" therefore never needed to mean "no clock"; refusing
// registration only removed the clock the guest paces movies and streaming
// against. The fix is a virtual clock: registration succeeds and the pump
// calls the guest mixer once per audio quantum, samples dropped, silent. The historic
// registration hang was thread creation inside the guest's registration
// call; the pump thread is now created from the vblank host thread
// (Tw2AudioMaybeStartPump), and RegisterClient itself only stores the
// callback and sets an atomic. Escape hatch restoring the old refusal:
// tw2-audio-no-virtual.txt / TW2_AUDIO_NO_VIRTUAL=1.
#pragma once

#include <cmath>
#include <cstdint>

namespace tw2_audio_clock {

enum class Mode {
  kRefuse,        // old behaviour: registration fails, no clock at all
  kVirtualClock,  // registration succeeds, quantum pump, samples dropped
  kOutputClock,   // virtual clock + AAudio output device (samples played)
};

// 585 (device-proven 2026-12-25): refusal is the DEFAULT. 583 with
// tw2-audio-no-virtual.txt drew fast, smooth, flicker-free menus at
// ~31 fps; the virtual-clock path hung registration and drew nothing
// in 582/583. The virtual clock is now opt-in only
// (tw2-audio-virtual.txt / TW2_AUDIO_VIRTUAL), and the no-virtual flag
// still wins over the opt-in. off/on files no longer enable anything:
// both refuse, exactly the proven 572/583-no-virtual semantics.
// 2026-12-29 output slice: tw2-audio-output.txt / TW2_AUDIO_OUTPUT opts
// into the AAudio device and implies the virtual clock (one flag to
// test). Precedence, safest first: no-virtual refuses everything (the
// proven drawing escape); audio-off vetoes sound but keeps the silent
// clock when output/virtual was requested; output beats plain virtual.
// off/on alone still refuse, exactly as since 585.
inline Mode DecideMode(bool off_requested, bool /*on_requested*/,
                       bool no_virtual_requested,
                       bool virtual_opt_in = false,
                       bool output_opt_in = false) {
  if (no_virtual_requested) return Mode::kRefuse;
  if (output_opt_in && !off_requested) return Mode::kOutputClock;
  if (virtual_opt_in || output_opt_in) return Mode::kVirtualClock;
  return Mode::kRefuse;
}

// ---- pump quantum + schedule ------------------------------------------------
// F44 (2026-12-25, intro pacing audit): the F34 pump ran at 60 Hz, but a
// 360 render-driver quantum is 256 samples at 48 kHz = 5.333 ms, i.e.
// 187.5 callbacks/s, and the guest mixer submits one such frame per
// callback. At 60 Hz the virtual clock therefore ran at 32% of real
// time: a CRI movie pacing against samples consumed would advance its
// audio position 3.125x too slowly even with registration fixed. The
// legacy 60 Hz period stays available (tw2-audio-60hz.txt /
// TW2_AUDIO_60HZ) as a same-APK A/B escape if the faster pump ever
// hurts on device.
inline constexpr int64_t kSampleRateHz = 48000;
inline constexpr int64_t kSamplesPerQuantum = 256;
inline constexpr int64_t kQuantumNs =
    kSamplesPerQuantum * 1000000000LL / kSampleRateHz;  // 5,333,333 ns
inline constexpr int64_t kLegacyQuantumNs = 1000000000LL / 60;

inline int64_t DecideQuantumNs(bool legacy_60hz_requested) {
  return legacy_60hz_requested ? kLegacyQuantumNs : kQuantumNs;
}

struct NextStart {
  int64_t start_ns = 0;   // when the next callback round may start
  uint64_t dropped = 0;   // whole quanta skipped by this resync
};

// No-burst schedule. `scheduled_ns` is when the next round was due,
// `now_ns` when the previous round actually finished. On time or less
// than one quantum late: keep the schedule (at most one immediate
// catch-up round). A whole quantum or more late (slow/spinning mixer
// callback, suspend): skip the missed quanta and resync a full period
// out, so callbacks can never run back-to-back in a burst that hogs a
// core and jumps the guest audio position. The old loop only resynced
// after falling 4 periods behind, which with a callback slower than
// the period meant repeated bursts of immediate callbacks.
inline NextStart DecideNextStart(int64_t scheduled_ns, int64_t now_ns,
                                 int64_t period_ns,
                                 bool legacy_resync_escape = false) {
  if (period_ns <= 0 || now_ns < scheduled_ns + period_ns)
    return {scheduled_ns, 0};
  const uint64_t dropped =
      static_cast<uint64_t>((now_ns - scheduled_ns) / period_ns);
  // work696 audit: resyncing a full period past `now` added a whole
  // quantum of sleep after a callback that had already overrun by
  // >=2 quanta, so a sustained heavy mixer callback (say 12 ms) ran
  // the guest dialogue/movie clock at 12/(12+5.33) = 69% of the rate
  // the callback cost alone imposes - slower than necessary, with
  // dropped-quanta naming the loss but the schedule compounding it.
  // Resync to `now` instead: the next round runs at once, the
  // schedule then advances one period from there, and a still-heavy
  // callback repeats the same accounting - interval = callback cost,
  // never a back-to-back burst beyond that one immediate round.
  // Escape tw2-audio-legacy-resync.txt restores now+period exactly.
  return {legacy_resync_escape ? now_ns + period_ns : now_ns, dropped};
}

// A mixer callback that never returns (XMA stub spin shape) stops the
// virtual clock with no log line of its own: the slow-callback line
// only prints after return. The vblank thread therefore names an
// in-flight callback once it has been running implausibly long.
inline bool PumpStuck(int64_t in_flight_age_ms, bool already_said) {
  return !already_said && in_flight_age_ms >= 2000;
}

// XMA stub call logging cadence: first calls name the shape, then a
// sparse heartbeat that stops before a tight guest poll loop could
// flood the log (the pump stats line carries the cumulative totals).
inline bool ShouldLogXmaCall(uint64_t call_number) {
  return call_number <= 8 ||
         (call_number % 10000 == 0 && call_number <= 100000);
}

// ---- movie-stall finish decision -------------------------------------------
// The existing finish hack ran only inside the player's per-frame tick.
// In 572 that tick stopped entirely during loading (last tick log call
// 1200 at t~125 s, no call 1800 in the next 456 s), so it could never
// fire for prolog_loop; and for intro it required 1500 stalled ticks +
// 25 s + a 10 s escalation even when stage 1 wrote nothing (CRI object
// null, bb8 status 0 in every tick line), so the user skipped first.
// This decision is wall-clock based and is evaluated both from the tick
// and from a vblank-driven watchdog, so a dead tick cannot veto it.
enum class StallAction {
  kNone,
  kFinishCri,     // stage 1: CRI/work-object status word -> 7
  kFinishPlayer,  // stage 2: player's own status word -> 7
  kCancelStage,   // 590: pictures resumed after stage 1; escalation cancelled
};

struct StallInput {
  uint64_t since_entry_pictures = 0;  // pictures decoded for this player
  int64_t entry_age_ms = 0;           // time in status 5
  int64_t no_progress_ms = 0;         // time since last decoded picture
  int64_t sfv_age_ms = -1;            // time since last '@SFV' chunk (-1: none)
  int written_stage = 0;              // 0 none, 1 stage1 done, 2 done
  bool stage1_wrote = false;          // stage 1 actually wrote a word
  int64_t stage_age_ms = 0;           // time since stage 1
  uint64_t pictures_since_stage1 = 0;  // 590: decoded after stage 1 fired
};

inline StallAction DecideStall(const StallInput& in) {
  if (in.written_stage >= 2)
    return StallAction::kNone;
  if (in.written_stage == 1) {
    // 590 (589 audit W1): stage 1 can fire during a transient picture gap
    // (loading-burst CPU starvation) and pictures then resume. Escalating
    // anyway force-finishes a healthy looping player (prolog_loop) mid-load.
    // Any picture decoded after stage 1 cancels the escalation; a later
    // genuine stall re-enters stage 1 after another 8 s without progress.
    if (in.pictures_since_stage1 > 0)
      return StallAction::kCancelStage;
    // Stage 1 wrote nothing (572 shape: CRI null, bb8 status 0): waiting
    // cannot change that, escalate at the next evaluation instead of
    // after a fixed 10 s. If it did write, give the guest 5 s to leave
    // status 5 on its own before forcing the player's word.
    if (!in.stage1_wrote || in.stage_age_ms >= 5000)
      return StallAction::kFinishPlayer;
    return StallAction::kNone;
  }
  // A movie still producing pictures is left alone, however long it runs
  // (menu loop.usm in 572: pictures kept advancing).
  if (in.no_progress_ms < 8000 || in.entry_age_ms < 8000)
    return StallAction::kNone;
  // No picture for 8 s. If video data is still flowing (SFV recent) the
  // decoder is merely starved/slow; only finish when the video stream
  // itself has stopped, or when this player already produced pictures
  // and then stopped (prolog_loop: 33 pictures, then nothing).
  const bool video_stopped = in.sfv_age_ms < 0 || in.sfv_age_ms >= 8000;
  if (video_stopped || in.since_entry_pictures >= 1)
    return StallAction::kFinishCri;
  return StallAction::kNone;
}

// 584: pump-thread creation outcome. The latch (g_pump_started) is taken
// before Create() to stop ticker/vblank double-creation; it may only stay
// taken if Create() actually succeeded. On failure the caller must reset
// the latch and log the failure, so the 250 ms ticker retries instead of
// the pump being permanently disabled by one bad Create() while the log
// claimed success (the pre-584 shape).
inline bool PumpCreateSucceeded(bool create_returned_success) {
  return create_returned_success;
}
inline bool DecideResetPumpLatch(bool create_returned_success) {
  return !PumpCreateSucceeded(create_returned_success);
}

// ---- 674 boot gate (673 device-proven circular wait) ----------------------
// 673 run 2 (tw2-audio-output.txt + tw2-xma-on.txt): the guest registers
// its render-driver client at boot, BEFORE Direct3D_CreateDevice, then
// spins on the main thread (lr sub_82D9D490+0x6C) waiting for the audio
// callback. The 671 gate held the pump until the guest presented a frame,
// but no device/render thread could exist until registration returned and
// the callback ran: pump waited for a frame, guest waited for the pump.
// At 15 s the gate gave up permanently ("the guest is never called"), so
// the guest could never unblock. Run 1 of the same build, without the
// flags, refused that boot registration and booted/presented fine, and
// the guest registered again ~11 s in, after presents. So: refuse a
// registration that arrives before the guest has presented anything
// (exactly the proven refusal semantics), accept a later one and start
// pump/AAudio then. Escape tw2-audio-no-boot-gate.txt /
// TW2_AUDIO_NO_BOOT_GATE restores accept-at-boot for A/B; the timeout
// below is what keeps that path from deadlocking.
enum class BootRegistration { kRefuseBootClient, kAcceptClient };

inline BootRegistration DecideBootRegistration(uint64_t frames_presented,
                                               bool no_boot_gate_escape) {
  if (frames_presented == 0 && !no_boot_gate_escape)
    return BootRegistration::kRefuseBootClient;
  return BootRegistration::kAcceptClient;
}

// An accepted client whose guest then presents nothing must not sit in a
// permanent give-up state: after this long with no frame since
// registration, start the pump anyway (timeout-start). The guest is
// either waiting on the callback (starting it is the only unblock) or
// loading (the callback is the clock it paces against). Once frames do
// advance, the present-dwell path governs instead of this timeout.
inline constexpr int64_t kAcceptedNoFrameTimeoutMs = 2000;

inline bool DecideTimeoutStartPump(int64_t ms_since_registration,
                                   bool frame_since_registration) {
  return !frame_since_registration &&
         ms_since_registration >= kAcceptedNoFrameTimeoutMs;
}

// ---- stall survival (post-674 audit) -------------------------------------
// 674 removed the boot permanent give-up but kept one in the stall path:
// pump running + presents flowed + 10 s without a present set
// g_pump_give_up forever (pump thread exits, AAudio closed, later
// registrations accepted but never pumped). A >10 s loading/skull stretch
// or backgrounding - both known lanes - therefore killed the audio clock
// for the rest of the run and could re-stick dialogue after loading. On
// console the audio clock does not stop because video stalls; CRI/dialogue
// pacing needs it most exactly then. A parked callback cannot be
// reclaimed either way, so stopping buys nothing when callbacks return.
// Default: keep pumping through the stall, log start/resume once per
// episode. Escape tw2-audio-stall-give-up.txt / TW2_AUDIO_STALL_GIVE_UP
// restores the old permanent stop for A/B.
enum class PumpStallAction { kKeepPumping, kGiveUpPermanently };

inline PumpStallAction DecideStallAction(int64_t ms_since_last_present,
                                     bool presents_flowed,
                                     bool stall_give_up_escape) {
  if (presents_flowed && stall_give_up_escape &&
      ms_since_last_present > 10000)
    return PumpStallAction::kGiveUpPermanently;
  return PumpStallAction::kKeepPumping;
}

// ---- bounded recovery (677 audit) ----------------------------------------
// Three one-way doors remained at 677: an XMA Setup failure stubbed XMA
// for the whole run, an AAudio open/error disabled output for the whole
// run, and the device-pacing wait could block a pump round for a flat
// 50 ms (~9 quanta) however little excess audio was buffered. A route
// change, a backgrounding, or a transient HAL/kernel failure during a
// loading stall therefore silenced the rest of the session even though
// the virtual clock (and dialogue pacing) survived. Recovery is bounded
// and backed off so a permanently broken device cannot wedge the pump
// thread in an open/Setup loop; escapes restore the one-way behaviour.
inline constexpr int kMaxRecoveryAttempts = 5;
inline constexpr int64_t kRecoveryBackoffMs = 2000;
inline constexpr int64_t kRecoveryExhaustedRetryMs = 60000;

inline bool DecideRecoveryRetry(int attempts_done,
                                int64_t ms_since_last_failure,
                                bool no_retry_escape) {
  if (no_retry_escape) return false;
  if (attempts_done < kMaxRecoveryAttempts)
    return ms_since_last_failure >= kRecoveryBackoffMs;
  // Budget exhausted is not a one-way door either (679 audit): a Setup /
  // AAudio failure caused by boot-time memory or route pressure can clear
  // minutes later, and one retry a minute cannot spin a thread or wedge
  // the pump. The caller's escape still restores the permanent stub.
  return ms_since_last_failure >= kRecoveryExhaustedRetryMs;
}

// Duplicate render-driver registration (679 audit): the same callback+
// argument registered twice (guest re-registers after the boot refusal
// without unregistering, or two guest threads race) used to occupy two
// slots, so the pump called the mixer twice per quantum and it submitted
// two frames per round. Device pacing then spaced rounds by two quanta
// of consumption: the guest audio/dialogue clock ran at half speed with
// every counter looking alive. Exact pair only - same callback with a
// different argument is a different client and stays distinct. Escape
// tw2-audio-allow-duplicate-client.txt restores the old behaviour.
inline bool DecideDuplicateClient(uint32_t existing_callback,
                                  uint32_t existing_argument,
                                  uint32_t new_callback,
                                  uint32_t new_argument,
                                  bool allow_duplicate_escape) {
  return !allow_duplicate_escape && new_callback != 0 &&
         existing_callback == new_callback &&
         existing_argument == new_argument;
}

// Settings-panel volume gain (679 audit): tw2-volume.txt 0-100, 90 =
// master 0.6 (unchanged, so an existing panel setting sounds identical),
// but the old linear map capped the panel at 0.667 while the loud flag
// reaches 1.0 - centre-channel dialogue through the downmix (0.707 x
// master) could not be made loud enough from the panel on a phone
// speaker. Above 90 the curve now reaches 1.0 at 100. Out-of-range
// input clamps instead of being silently ignored by the caller.
inline float DecideVolumeGain(int volume_percent) {
  const int v = volume_percent < 0 ? 0
                : (volume_percent > 100 ? 100 : volume_percent);
  if (v <= 90) return 0.6f * float(v) / 90.0f;
  return 0.6f + 0.4f * float(v - 90) / 10.0f;
}

// How long one device-paced pump round may wait for ring space. The
// excess over the pacing target drains at the sample rate, so waiting
// longer than that (+ one quantum + slack) cannot be consumption the
// round is waiting for; it only delays the guest clock. Clamped to
// [5, 50] ms: the old flat cap stays the ceiling for a large burst.
inline int64_t DecideCreditWaitMs(uint64_t occupancy_frames,
                                  uint64_t target_frames) {
  if (occupancy_frames <= target_frames) return 5;
  const uint64_t excess = occupancy_frames - target_frames +
                          static_cast<uint64_t>(kSamplesPerQuantum);
  const int64_t wait_ms =
      static_cast<int64_t>(excess * 1000 / kSampleRateHz) + 5;
  return wait_ms < 5 ? 5 : (wait_ms > 50 ? 50 : wait_ms);
}

// work953 audit: the pacing target was a fixed 1024 frames whatever
// the device burst / actual data-callback size. framesPerDataCallback
// is only a hint to AAudio; a stream whose callback takes more frames
// than the target (burst > ~768) therefore underran every callback -
// the ring was paced to hold less than one callback, so each callback
// played the buffered part then silence, and device pacing spaced
// guest rounds by the buffered part only, running the guest audio
// clock at target/callback of real time. Target at least one whole
// callback plus a quantum of refill headroom, capped well inside the
// 8192-frame ring; bursts at or below 768 keep the exact old target.
inline constexpr uint64_t kPacingTargetMinFrames = 1024;
inline constexpr uint64_t kPacingTargetMaxFrames = 6144;
inline uint64_t DecidePacingTargetFrames(int64_t callback_frames) {
  if (callback_frames <= 0) return kPacingTargetMinFrames;
  const uint64_t want = static_cast<uint64_t>(callback_frames) +
                        static_cast<uint64_t>(kSamplesPerQuantum);
  if (want < kPacingTargetMinFrames) return kPacingTargetMinFrames;
  return want > kPacingTargetMaxFrames ? kPacingTargetMaxFrames : want;
}

// work953 audit: the no-consumption watchdog was only evaluated
// inside WaitForCredit's occupancy>=target wait loop. A wedged
// stream (no callback, no error callback) whose guest rounds submit
// nothing landed - zero-submit, null samples, or try-lock drops, the
// work918 anti-spin shapes - returned before the loop every round,
// so the watchdog never fired, output stayed "active" on a dead
// route, and the first dialogue after the pause was submitted into
// the wedged ring and drained away on the eventual restart. A
// started AAudio stream's callback is clock-driven whether or not
// the guest submits, so stale consumption is wedged in every round
// shape; the caller evaluates this at WaitForCredit entry too.
inline bool DecideNoConsumptionWatchdog(int64_t ms_since_last_consumed,
                                        int64_t threshold_ms) {
  return threshold_ms > 0 && ms_since_last_consumed >= threshold_ms;
}

// work1031c: the watchdog threshold was a flat 500 ms from
// activation, including before the stream's FIRST data callback.
// AAudioStream_requestStart is asynchronous (NDK docs: after the
// call the state is STARTING or STARTED; the callback starts
// being called after it), and Oboe's default timeout for stream
// state changes such as start is 2000 ms - so a route whose
// first callback lands 500-2000 ms after activation (route
// negotiation, Bluetooth/HAL start) was disabled as "wedged"
// before it ever consumed, and every bounded reopen repeated
// the same 500 ms window after its 2 s backoff: a healthy but
// slow-starting route could never become audible, and the
// restart budget burned to one retry a minute blaming the
// route. Grace applies only until first consumption on this
// stream; once a callback has consumed, the steady 500 ms
// wedged-stream threshold is exact as before. Escape
// tw2-audio-no-start-grace.txt restores the flat 500 ms.
inline constexpr int64_t kNoConsumptionSteadyMs = 500;
inline constexpr int64_t kNoConsumptionStartGraceMs = 2000;
inline int64_t DecideNoConsumptionThresholdMs(
    bool consumed_since_start, bool no_start_grace_escape) {
  return (consumed_since_start || no_start_grace_escape)
             ? kNoConsumptionSteadyMs
             : kNoConsumptionStartGraceMs;
}

// work1032c: AAudio lifecycle calls (dlopen/openStream/
// requestStart in Start, requestStop/close in StopAndDisable,
// reopen in MaybeRestart) all run on the pump thread - the
// guest audio clock thread - between mixer rounds. Those are
// binder calls into audioserver; PPSSPP moved open/start/close
// to a dedicated thread after ANRs with the UI thread parked in
// AAudioStream open/requestStop/waitForStateChange on slow
// devices. Here a slow lifecycle call stalls every guest mixer
// callback for its whole duration (CRI/dialogue pacing frozen,
// pump stats silent), worst exactly on the error/route-change
// path where audioserver is already wedged, and nothing timed
// it: PumpStuck watches only the guest callback, window-max-call
// only its cost, so a pump parked in close/open read exactly
// like a guest-side freeze. Price it: one log line + census
// counters when a lifecycle call eats >=50 ms (~9 quanta);
// moving lifecycle off the pump thread is the fix this prices,
// not done blind in a held delta.
inline constexpr int64_t kLifecycleStallMs = 50;
inline bool DecideLifecycleStall(int64_t duration_ms) {
  return duration_ms >= kLifecycleStallMs;
}

// work1033c: the remaining host calls between mixer rounds on
// the pump/clock thread, same >=50 ms stall bar: the ~1 Hz
// WaitForCredit dev snapshot (getState/getXRunCount/
// getFramesRead/getTimestamp - local in the MMAP path, but
// AudioTrack binder queries in the legacy shared path, worst
// on a wedged route) and the ~10 s pump stats block (live
// volume FlagFileRead = flag mutex + stat/fopen/fread on
// FUSE Download storage, XMA backstop, census + stats LOGI =
// log mutex + fflush to the same FUSE file). None was timed:
// window-max-call covers only the guest callback and
// lifecycle1032 only Start/Stop, so a pump parked in any of
// these read exactly like a guest freeze. Census only; moving
// volume/stats off the clock thread is the fix this prices.
inline bool DecideHostCallStall(int64_t duration_ms) {
  return DecideLifecycleStall(duration_ms);
}

// work1034c: the submit heartbeats were the remaining unbounded
// host IO *inside* the guest mixer callback. SubmitFrame (glue)
// and SubmitGuestFrame (output) each LOGI on the first 8 submits
// and every 1875th (~10 s): log mutex + fputs + fflush to FUSE
// Download storage, on the pump/clock thread, inside the guest
// call window-max-call measures but cannot name (guest mixer vs
// host log park read identically), worst in the first 8 quanta
// of the intro (16 lines) and whenever another thread holds the
// log mutex across its own FUSE write. XAudio2/AAudio callback
// contract is bounded time: no locks, logging or file IO on the
// audio thread; count/snapshot with atomics and let a normal
// thread report. Fix, not census: both heartbeats snapshot into
// atomics in the callback and the pump emits the identical line
// between rounds (output drain in WaitForCredit, glue drain
// after the client loop), timed at the same >=50 ms bar as
// submit1034. A heartbeat overwritten before the drain (producer
// off the pump thread outrunning one round) counts coalesced
// instead of blocking. First-call flag reads in SubmitGuestFrame
// (volume-ramp / black-census escapes, flag mutex + FUSE stat)
// are primed in Start() on the pump thread for the same reason.
inline bool DecideSubmitLogHeartbeat(uint64_t submit_number) {
  return submit_number <= 8 || submit_number % 1875 == 0;
}
// Glue heartbeat wording kind: 0 queued, 1 scanned-but-inactive,
// 2 null/unscanned (exact pre-1034c SubmitFrame text split).
inline int DecideSubmitLogKind(bool scanned, bool device_active) {
  return scanned && device_active ? 0 : (scanned ? 1 : 2);
}

// work1035c: LOGI (log mutex + fputs + fflush to FUSE Download
// storage, unbounded) was still emitted while holding two audio
// locks on guest threads, after work1034c removed it from the
// mixer callback itself:
//  - XmaDecoder::WriteRegister capture branch logged the first
//    8 / every-10000th pre-Setup write under g_xma_pending_mutex,
//    the same mutex MaybeSetupXma needs to publish
//    setup_done/replaying and snapshot the replay drain, and the
//    census try-locks. A log park there delayed Setup
//    publication/replay (alloc waiters, dialogue voices) for the
//    whole FUSE write, unnamed: alloc-wait / setup stamps read
//    it as slow Setup.
//  - AudioSystem::UnregisterClient logged invalid / kept /
//    unregistered under g_client_claim_mutex for its whole
//    body, blocking RegisterClient claim/publish and other
//    unregisters on guest threads. RegisterClient's own new
//    paths already state the rule ("no log IO under the claim
//    mutex"); unregister was the remaining violator.
// XAudio2/AAudio contract (bounded callback, no locks/logging/
// file IO; report from a normal thread) and Xenia's split of
// guest-callback worker from backend submit say the same: a
// lock whose contenders pace audio must never be held across
// unbounded IO. Fix, not census: snapshot the log fields under
// the lock, emit the identical lines after unlocking, and time
// that emission at the >=50 ms bar as lock1035 -- the price
// that used to be paid with the lock held. Site 0 = no deferred
// line (never a stall), 1 = pending-write, 2 = claim-unregister.
inline bool DecideLockLogStall(int site, int64_t duration_ms) {
  return (site == 1 || site == 2) &&
         DecideHostCallStall(duration_ms);
}

// ---- work1036c: XMA Real-call completion waits ------------------------------
// Every other audio wait in the wrapper is bounded and timed:
// alloc wait (cap/cooldown/budget), construct wait (cap), replay
// wait (50 ms cap), credit wait (50 ms cap), lifecycle/snapshot/
// submit/lock-log host calls (>=50 ms stall census). The four
// Tw2Xma*Real forwards were the exception: unbounded, untimed,
// and with no in-flight naming, so a guest thread parked inside
// the real decoder read exactly like a guest-side freeze. In
// Xenia's shape BlockOnContext waits (poll=false) or polls
// (poll=true) for the context mutex, Work() holds that mutex
// across decode, and Release/WriteRegister contend for the same
// context state -- a decode pass that never finishes therefore
// parks the next voice-pool command, and the wrapper could not
// name which op, or even that it was inside the decoder at all
// (block/block-true totals only move on entry/return). CRI ADX
// documents the same completion shape (voice-pool/PCM-output
// waits that never relinquish until output completes), so the
// ADX intro freeze is consistent with, not proof of, a parked
// completion wait. Census only, behaviour-preserving: per-op
// in-flight count + continuous-in-flight age (first entrant's
// start, kept while the op never drains to zero; -1 when idle),
// stall count + max at the shared >=50 ms bar, and the Block
// poll/wait split (block-wait 0 in a freeze run clears the
// unbounded form). Op: 0 alloc, 1 release, 2 block, 3 write.
inline bool DecideXmaRealStall(int op, int64_t duration_ms) {
  return op >= 0 && op < 4 && DecideHostCallStall(duration_ms);
}
inline int64_t DecideXmaInFlightAgeMs(uint64_t in_flight,
                                      int64_t start_ms,
                                      int64_t now_ms) {
  if (in_flight == 0 || start_ms <= 0 || now_ms < start_ms) {
    return -1;
  }
  return now_ms - start_ms;
}

// ---- work1037c: XMA voice-pool occupancy + hold timing ---------------------
// work1036c timed each Tw2Xma*Real forward, but pool occupancy
// itself was still unnamed: census alloc-ok minus total release
// is not outstanding, because release mixes real forwards with
// pre-Setup stub answers, invalid-context guards and null-
// decoder drops, and no field carried high-water against the
// 320-context pool, per-context hold time (alloc -> release),
// oldest outstanding age, duplicate alloc (decoder handing the
// same context out twice) or unmatched release (release of a
// context the wrapper never allocated). A pool slowly leaking
// or holding voices until AllocateContext returns 0 -- CRI ADX
// voice pools steal/stop when no voice is free, and Xenia's
// AllocateContext acquires a free bitmap slot or fails -- read
// identically to healthy churn, and dialogue starvation could
// not be split from script/subtitle state. Census only,
// behaviour-preserving, lock-free: alloc-ok claims a slot in a
// fixed ptr/stamp table, a real release matches it and prices
// the hold; the 1 Hz census scans for the oldest stamp.
// Buckets: -1 unknown/skew, 0 <1 s, 1 1-10 s, 2 10-60 s,
// 3 >=60 s (long-lived music contexts can sit in 2/3 healthily;
// conviction needs outstanding near the pool size with
// alloc-zero rising, see report kill gates).
inline constexpr uint64_t kXmaContextPoolSize = 320;
inline int DecideXmaHoldBucket(int64_t hold_ms) {
  if (hold_ms < 0) return -1;
  if (hold_ms < 1000) return 0;
  if (hold_ms < 10000) return 1;
  if (hold_ms < 60000) return 2;
  return 3;
}
inline int64_t DecideXmaOldestAgeMs(uint64_t outstanding,
                                    int64_t oldest_stamp_ms,
                                    int64_t now_ms) {
  if (outstanding == 0 || oldest_stamp_ms <= 0 ||
      now_ms < oldest_stamp_ms) {
    return -1;
  }
  return now_ms - oldest_stamp_ms;
}
// 0 normal, 1 >=80% of pool, 2 at/over pool size.
inline int DecideXmaPoolPressure(uint64_t outstanding) {
  if (outstanding >= kXmaContextPoolSize) return 2;
  if (outstanding * 5 >= kXmaContextPoolSize * 4) return 1;
  return 0;
}

// ---- quantum floor + soft clip + recovery reset (678 audit) --------------
// Device pacing alone bursts: WaitForCredit returns at once while ring
// occupancy is under its 1024-frame (4-quanta) target, so the pump ran
// ~4 mixer callbacks back-to-back then paused ~21 ms. Average rate was
// right; instantaneous cadence was not the console's 5.33 ms interrupt,
// and the burst competes with render/record in one lump. Floor each
// device-paced round to one quantum once a 2-quanta cushion exists
// (below that, bursting is how the cushion is built after start/restart/
// underrun, and flooring from an empty ring would underrun). Escape
// tw2-audio-no-quantum-floor.txt restores pure device pacing.
inline constexpr uint64_t kQuantumFloorMinOccupancy =
    2 * static_cast<uint64_t>(kSamplesPerQuantum);
// Returns the absolute deadline to sleep_until, or 0 for no floor this
// round (caller re-arms deadline = now + period). Absolute, not a
// relative sleep_for: Android sleep overshoot would otherwise
// accumulate and run the guest clock under 48 kHz. A deadline up to one
// period in the past still returns (one immediate catch-up round,
// average preserved); older than that resyncs instead of bursting.
inline int64_t DecideQuantumFloorSleepUntilNs(int64_t deadline_ns,
                                              int64_t now_ns,
                                              int64_t period_ns,
                                              uint64_t occupancy_frames,
                                              bool no_floor_escape) {
  if (no_floor_escape || period_ns <= 0 || deadline_ns <= 0 ||
      occupancy_frames < kQuantumFloorMinOccupancy ||
      deadline_ns < now_ns - period_ns)
    return 0;
  return deadline_ns;
}

// Downmix hard-clamped at +-1: centre dialogue + FL/FR + surrounds at
// master 0.6 can exceed that on loud lines, and hard clipping is the
// harshest failure for speech intelligibility. Soft knee above 0.9,
// asymptote 1.0, identity below the knee (quiet dialogue untouched).
// Escape tw2-audio-hard-clamp.txt. Caller counts |x|>1 separately, so
// the log still names how much clipping demand there was.
inline float SoftClipSample(float x, bool hard_clamp_escape) {
  // 681 audit: individual guest samples are zeroed when non-finite, but
  // the downmix sum can still overflow to +/-Inf, and Inf + (-Inf)
  // across channels is NaN. NaN passed every comparison below and
  // reached the AAudio ring as a NaN float (mute/click/HAL-dependent);
  // Inf soft-clipped to the asymptote only by tanh luck. Name the
  // contract: NaN -> silence, +/-Inf -> full scale, finite unchanged.
  if (std::isnan(x)) return 0.0f;
  if (std::isinf(x)) return x > 0.0f ? 1.0f : -1.0f;
  if (hard_clamp_escape)
    return x > 1.0f ? 1.0f : (x < -1.0f ? -1.0f : x);
  const float ax = x < 0.0f ? -x : x;
  if (ax <= 0.9f) return x;
  const float y = 0.9f + 0.1f * std::tanh((ax - 0.9f) * 10.0f);
  return x < 0.0f ? -y : y;
}

// Bounded AAudio restarts never reset: 5 route changes spread over a
// long session exhausted recovery permanently, same one-way door the
// 677 patch removed for a single failure. A stream that stayed up a
// minute has proven the route; its next failure starts a fresh budget.
inline bool DecideResetRecoveryAttempts(int64_t active_duration_ms) {
  return active_duration_ms >= 60000;
}


// ---- client lifecycle + invalid XMA context + gain ramp (680 audit) ------
// Dedupe (680) returns the existing index for an exact re-registration,
// but UnregisterClient still cleared the slot unconditionally: guest
// registers twice, unregisters once (its own bookkeeping says one client
// remains), pump stops calling the mixer and dialogue clock dies with
// clients=0 in stats. Refcount the shared slot; only the last unregister
// removes it. Escape tw2-audio-no-client-refcount.txt restores old clear.
enum class UnregisterAction { kKeepClient, kRemoveClient };
inline UnregisterAction DecideUnregister(int refs, bool no_refcount_escape) {
  return (!no_refcount_escape && refs > 1) ? UnregisterAction::kKeepClient
                                           : UnregisterAction::kRemoveClient;
}

// AllocateContext before Setup returns 0 and the stub returns
// 0xFFFFFFFF; a guest that caches either and later calls
// ReleaseContext/BlockOnContext AFTER Setup forwarded that bogus pointer
// straight into the real decoder. No context = not blocked / nothing to
// release, exactly the pre-Setup stub semantics. Escape
// tw2-xma-no-invalid-context-guard.txt restores forwarding.
inline bool IsInvalidXmaContext(uint32_t guest_ptr) {
  return guest_ptr == 0 || guest_ptr == 0xFFFFFFFFu;
}

// Registration-path log cadence: a guest retrying a refused boot
// registration (or duplicate) in a loop logged every call - filesystem
// flag reads plus a log line per retry can slow the very boot/dialogue
// it is waiting on. Same first-8-then-sparse cadence as XMA calls; the
// counters in pump stats keep the totals.
inline bool ShouldLogRegistrationEvent(uint64_t event_number) {
  return ShouldLogXmaCall(event_number);
}

// Live volume (680) steps master gain instantly on the stats round: a
// panel jump 20->100 is a click/step in dialogue. Ramp the applied gain
// toward the target by at most 0.02 per quantum (full swing ~0.27 s),
// monotone, never overshooting. Escape tw2-audio-no-volume-ramp.txt.
inline float DecideGainRamp(float current, float target, bool no_ramp_escape) {
  if (no_ramp_escape) return target;
  const float step = 0.02f;
  if (target > current + step) return current + step;
  if (target < current - step) return current - step;
  return target;
}

// ---- lifecycle guards + register-log cadence (681 audit) ------------------
// RegisterClient's entry breadcrumb logged EVERY call, defeating the
// 680 refusal/duplicate cadence: a guest retrying the refused boot
// registration in a loop paid log IO on its main thread per retry -
// the boot/dialogue path the cadence exists to protect. Same
// first-8-then-sparse cadence; totals ride pump stats
// (register-entries/boot-refusals). Escape
// tw2-audio-no-register-log-cadence.txt restores every-call logging.
inline bool ShouldLogRegisterEntry(uint64_t entry_number,
                                   bool no_cadence_escape) {
  return no_cadence_escape || ShouldLogRegistrationEvent(entry_number);
}

// UnregisterClient on a slot nobody claimed (double unregister, stale
// index) cleared zeros under the claim mutex and said nothing, so a
// log could not name that lifecycle shape at all. Guard only the
// unclaimed case: claimed with refs<=0 is an inconsistency the old
// clear recovers (freeing the slot), so it is counted but still
// cleared. A double unregister AFTER the slot was re-claimed by a new
// client is indistinguishable by index alone and is NOT claimed fixed.
inline bool IsInvalidUnregister(bool claimed, int refs) {
  return !claimed || refs <= 0;
}
inline bool ShouldGuardUnregister(bool claimed, int /*refs*/) {
  return !claimed;
}

// SubmitFrame ignored its index entirely: a submit for an
// unregistered/out-of-range client (stale voice after unregister)
// played exactly like a live one, and a null samples pointer counted
// as submitted. The index semantics of the archive caller are
// unproven on device, so dropping by default could silence all
// sound if the archive passes something else: default only counts
// and names would-be-invalid submits (invalid-submit in pump stats,
// first calls logged); opt-in tw2-audio-submit-index-guard.txt drops
// them, as the zero-download A/B if a log shows stale submits.
inline bool IsValidSubmitIndex(uint64_t index, uint64_t max_clients,
                               bool claimed) {
  return index < max_clients && claimed;
}
inline bool DecideDropInvalidSubmit(bool valid_index, bool samples_null,
                                    bool guard_opt_in) {
  return guard_opt_in && (!valid_index || samples_null);
}

// ---- ring/callback/peak guards + wrapped-cell reuse (682 audit) --------
// Ring occupancy was tail-head unsigned: any head>tail state (restart
// drain racing a late consumer, a future producer bug) wrapped to a
// near-2^64 occupancy, so WaitForCredit timed out every round and the
// stats line lied. Occupancy is a count; clamp the impossible state to
// empty (the producer overrun check keeps its own tail/head arithmetic).
inline uint64_t RingOccupancy(uint64_t tail, uint64_t head) {
  return tail >= head ? tail - head : 0;
}

// AAudio data callback trusted num_frames/audio_data: a negative frame
// count cast to uint64_t in the consumed total (corrupting every later
// stats line) and refreshed last-consumed, masking the no-consumption
// watchdog; a null buffer with frames>0 dereferenced. Process nothing
// for either shape and do not refresh consumption - the watchdog is
// exactly what should fire if the HAL keeps calling like that.
inline int32_t DecideDataCallbackFrames(int32_t num_frames,
                                        bool has_buffer) {
  return (has_buffer && num_frames > 0) ? num_frames : 0;
}

// Pre-clip peak stats: a downmix sum overflowing to Inf stored Inf in
// the non-resetting peak-peek, so every later pump-stats line read
// peak-peek inf and silent-vs-PCM naming was lost for the run. Cap the
// STATS value (samples themselves are soft-clipped separately); NaN
// names as 0, anything past the cap is already 'clipping hard'.
inline float CapPeakForStats(float peak) {
  if (std::isnan(peak) || peak <= 0.0f) return 0.0f;
  return peak > 10.0f ? 10.0f : peak;  // Inf lands here too
}
// work1021c: signed twin for the DC frame mean. The mean summed
// raw finite guest samples while every peak/RMS stat capped at
// 10, so one huge finite sample (GuestSample zeroes only
// non-finite) drove the mean to huge/Inf: dc_max -- documented
// capped, never actually capped -- read Inf for the rest of
// the run and the frame counted as DC. Cap each sample's
// contribution like the peak scan; normal audio (|x| <= 1)
// is untouched and the DC threshold decision is unchanged.
inline float CapSampleForStats(float sample) {
  if (std::isnan(sample)) return 0.0f;
  if (sample > 10.0f) return 10.0f;   // +Inf lands here too
  if (sample < -10.0f) return -10.0f;
  return sample;
}
// work1021c: AAudio getTimestamp leaves its outputs unmodified
// on error (NDK docs: InvalidState until Started, try again
// later), and the snapshot stored ts_frame only on success --
// so after the first success, every error snapshot kept the
// last good frame beside a fresh snap-age and an error
// ts-result, reading as a current presentation position that
// had merely frozen. An error snapshot has no frame: -1.
inline int64_t DecideDevTsFrame(int64_t ts_result, int64_t ts_frame) {
  return ts_result == 0 ? ts_frame : -1;
}

// Wrapped-arg cell reuse: every accepted registration allocated a fresh
// 4-byte guest cell and unregister dropped the pointer, leaking guest
// heap per register cycle and re-rolling the alloc-failure fallback
// (guest called with the raw argument as if it were a cell pointer).
// The cell is ours; keep it in the slot across unregister and rewrite
// its contents for the next client in that slot. Escape
// tw2-audio-no-wrapped-cell-reuse.txt restores alloc-per-registration.
inline bool DecideReuseWrappedCell(uint32_t cell, bool no_reuse_escape) {
  return !no_reuse_escape && cell != 0;
}

// work898: RegisterClient claims a slot under the claim mutex, then
// leaves it for the construct wait (up to kConstructWaitCapMs since
// work869), the wrapped-cell alloc and logging before publishing
// active. A stale unregister for the slot's previous occupant landing
// in that window clears claimed/identity and bumps generation; the
// registering thread must not then publish wrapped/active over the
// cleared (or re-claimed) slot - that left an active-but-unclaimed
// client the next registration could claim and overwrite while the
// pump called it. Publish (and the wrapped-cell rewrite) only while
// the claim is still this registration's: claimed, same generation,
// same callback+argument. Checked under the claim mutex, which
// UnregisterClient also takes, so check+publish is atomic against it.
inline bool DecidePublishClient(bool claimed, uint64_t generation_at_claim,
                                uint64_t generation_now,
                                bool identity_matches) {
  return claimed && generation_at_claim == generation_now &&
         identity_matches;
}

// ---- AllocateContext vs deferred Setup race (work694 audit) ---------------
// Construction+Setup are deferred to the vblank host thread at accepted
// registration (689), but the guest thread that just registered races
// ahead into engine/voice creation: every AllocateContext in the window
// (one vblank tick + Setup's 320 FFmpeg context allocations) returned 0
// (NO_MEMORY), and a voice created on that answer is never resurrected
// when Setup lands. Wait bounded for Setup instead, but only when it is
// actually imminent (DecideSetupImminent): before accepted registration
// (and before the work695 early construct after the first present)
// nothing is requested, so the boot window keeps returning 0 at once
// and the proven refusal boot shape is untouched. Never wait on the
// threads that drive Setup (vblank) or the mixer clock (pump): waiting
// there cannot be satisfied by the waiter and only stalls the clock.
// After a timeout, do not wait again for 10 s, so a voice pool created
// against a failed Setup cannot pay the cap per voice. Escape
// tw2-xma-no-alloc-wait.txt restores return-0.
//
// work696 audit warning #1 / work697 fix: the imminent test used to
// include "decoder constructed", which stays true forever after
// construction, and dropping that term alone would not have bounded
// anything - a failed Setup re-arms setup_requested, and
// DecideRecoveryRetry keeps retrying (2 s backoff, then once a minute
// past the attempt budget), so setup_requested also stays true for the
// whole run when Setup fails permanently. Every AllocateContext then
// paid a 2 s guest-thread stall once per 10 s cooldown, forever: a
// gameplay hitch shape. Imminent now means an attempt is pending,
// running, or due to start inside the wait window - never merely
// "a decoder exists" or "a retry is armed for a minute from now" -
// and DecideAllocWait additionally caps the total number of wait
// timeouts per run, so even a state this decider misreads (host thread
// never consuming a construct request, Setup wedged in progress) can
// stall guest threads at most kAllocWaitMaxTimeouts times, ever.
// Setup retries themselves are unchanged; only the guest-thread wait
// gives up, returning to the pre-694 return-0 answer, and voices
// allocated after a later Setup success still allocate for real.
inline constexpr int64_t kAllocWaitCapMs = 2000;
inline constexpr int64_t kAllocWaitTimeoutCooldownMs = 10000;
inline constexpr uint64_t kAllocWaitMaxTimeouts = 3;
inline bool DecideSetupImminent(bool construct_requested,
                                bool setup_requested,
                                bool setup_in_progress,
                                int setup_attempts_done,
                                int64_t ms_since_last_failure,
                                bool no_retry_escape) {
  // An attempt running right now is the window the wait exists for;
  // the old decoder-built term covered this only by accident, forever.
  if (setup_in_progress) return true;
  // Construction pending on the host thread (accepted registration or
  // work695 early construct): Setup follows on the same tick.
  if (construct_requested) return true;
  if (!setup_requested) return false;
  // First attempt has not run yet: it runs on the next host tick.
  if (setup_attempts_done <= 0) return true;
  // A failed Setup with retries escaped off will never run again;
  // waiting for it is a pure stall.
  if (no_retry_escape) return false;
  // Retry armed: imminent only if the next attempt starts inside the
  // wait window (2 s backoff while attempts remain, once a minute
  // past the budget), so the wait can actually observe it finish.
  const int64_t retry_due_ms = setup_attempts_done < kMaxRecoveryAttempts
                                   ? kRecoveryBackoffMs
                                   : kRecoveryExhaustedRetryMs;
  return ms_since_last_failure >= retry_due_ms - kAllocWaitCapMs / 2; // work869 margin, see slice-clock
}
inline bool DecideAllocWait(bool xma_on, bool setup_done,
                            bool setup_imminent, bool no_wait_escape,
                            bool on_setup_or_pump_thread,
                            int64_t ms_since_last_timeout,
                            uint64_t timeouts_so_far,
                            bool boot_imminent = false) {
  if (!xma_on || setup_done || !setup_imminent || no_wait_escape ||
      on_setup_or_pump_thread)
    return false;
  if (timeouts_so_far >= kAllocWaitMaxTimeouts) return false;
  // work869 audit: the 10 s cooldown was sized for a pool paying the
  // cap per voice against a FAILED Setup, but a sequential boot pool
  // burst hits it exactly when Setup is merely slow: voice 1 waits
  // the 2 s cap and times out, voices 2..N allocate inside the
  // cooldown and return 0 at once even if Setup lands 100 ms later -
  // the whole pool dies while the boot thread succeeds. While the
  // boot-construction thread is inside its bound, bypass the
  // cooldown only; the per-wait cap and the lifetime timeout budget
  // still bound total guest-thread delay to
  // kAllocWaitMaxTimeouts * kAllocWaitCapMs. Non-boot imminent
  // (accepted registration / retry) keeps the cooldown exactly.
  if (boot_imminent) return true;
  return ms_since_last_timeout < 0 ||
         ms_since_last_timeout >= kAllocWaitTimeoutCooldownMs;
}

// ---- work1009d: shared alloc-wait deadline for a sequential pool ------
// Audit of the budget above against 698's proven timing (both 500 ms
// construct caps missed; ctor+Setup multi-second or never): a pool
// created sequentially while Setup is merely slow burns one 2 s
// timeout per voice (boot_imminent bypasses only the cooldown), so
// after kAllocWaitMaxTimeouts voices the lifetime budget is spent
// and voices 4..N return 0 at once even if Setup lands 100 ms
// later - a partially dead pool, the exact shape the wait exists
// to prevent, reached by arithmetic rather than by a hung Setup.
// The long construct-wait flag (work1002) does not cover this: it
// waits for slot install, not Setup. Opt-in A/B only
// (tw2-xma-alloc-wait-long.txt, default OFF = byte-identical
// behaviour): all pool waits share one deadline anchored at the
// first alloc wait, so total guest-thread stall is bounded by
// kAllocWaitLongBudgetMs however many voices queue, and every
// voice allocating inside the window waits for the same Setup
// landing instead of dying on a spent per-voice budget. Past the
// deadline the answer is the pre-694 return-0, named by census
// alloc-waits/timeouts + first-alloc stamps (work1009d glue).
// Never default: an 8 s guest stall at boot is the 685 shape if
// Setup never lands; run only if census shows ctor/setup landing
// after the 2 s cap but inside this budget. Kill: setup-end past
// first-alloc + budget (or never) = cap family dead, lazy
// per-context construction (SDK archive) is the remaining lever.
inline constexpr int64_t kAllocWaitLongBudgetMs = 8000;
// Remaining shared-budget ms for a wait starting at now_ms, given
// the first alloc wait anchored at first_wait_start_ms (0 = this
// wait anchors it). 0 = budget spent, return 0 at once.
inline int64_t DecideAllocWaitRemainingMs(bool long_wait_opt_in,
                                          int64_t first_wait_start_ms,
                                          int64_t now_ms) {
  if (!long_wait_opt_in) return kAllocWaitCapMs;
  if (first_wait_start_ms <= 0 || now_ms <= first_wait_start_ms)
    return kAllocWaitLongBudgetMs;
  const int64_t remaining =
      kAllocWaitLongBudgetMs - (now_ms - first_wait_start_ms);
  return remaining > 0 ? remaining : 0;
}
// With the shared deadline the per-voice timeout budget must not
// kill the pool mid-window (that is the defect); the deadline
// itself is the bound. Without the opt-in, budget is unchanged.
inline bool DecideAllocWaitBudgetSpent(bool long_wait_opt_in,
                                       uint64_t timeouts_so_far) {
  return !long_wait_opt_in &&
         timeouts_so_far >= kAllocWaitMaxTimeouts;
}
// work1022c: the lifetime timeout budget counts wait EPISODES,
// but the glue incremented it per waiter. A voice pool created
// from parallel guest threads (all entering the wait together,
// all timing out together) burned the whole budget - and more -
// in one 2 s wall-clock stall, so no later episode could ever
// wait again even though the bound the budget exists for
// (kAllocWaitMaxTimeouts guest stalls) was paid once. A timeout
// counts only if no peer timeout was already stamped at/after
// this wait started; the glue CAS-claims the stamp so exactly
// one parallel waiter counts. Sequential pool waits are
// unchanged: each starts after the previous stamp, each counts.
inline bool DecideAllocWaitTimeoutCounts(int64_t last_timeout_ms,
                                         int64_t wait_start_ms) {
  return last_timeout_ms < wait_start_ms;
}

// ---- Wait for decoder construction / slot install (work869 audit) --------
// AllocateContext's wait only engages once the guest REACHES the
// wrapper. Before construction the archive's null xma_decoder_ slot
// check answers NO_MEMORY itself and the wrapper (and its wait) never
// runs, so a voice pool created after the boot refusal - or after an
// accepted registration whose construction is deferred to the vblank
// thread - races the host thread that installs the slot: guest wins,
// pool dead, alloc-before-setup stays 0 and the census cannot even
// name it. Registration therefore waits bounded for construction to
// land (slot install precedes the g_xma_decoder publish the waiter
// reads) before returning to the guest; Setup itself is still
// covered by the alloc wait once the wrapper is reachable. The wait
// is on the guest thread but construction never is (685 lesson): a
// hung ctor costs at most the cap, then the refusal/registration
// returns exactly as before. Escapes: tw2-xma-no-alloc-wait.txt (no
// guest-thread XMA wait at all) and, on the boot path,
// tw2-xma-no-boot-construct.txt.
inline constexpr int64_t kConstructWaitCapMs = 500;
// work1002 (work996 candidate A, separately gated, default OFF):
// 698 missed the 500 ms cap at both the boot refusal and the
// accepted registration, so the voice pool was born against a null
// slot. Raising the cap as a DEFAULT stays rejected (guest-thread
// stall at boot, 685 shape; work996) - but as an opt-in A/B
// (tw2-xma-construct-wait-long.txt) it is the cheapest test of
// "ctor+slot-install lands in 0.5-3 s": if it does, the pool is
// rescued with no other change; if the census still shows no
// decoder at 3 s, lazy per-context construction is required and
// no cap will save it. Bounded either way; the refusal/registration
// then returns exactly as before.
inline constexpr int64_t kConstructWaitLongCapMs = 3000;
inline int64_t DecideConstructWaitCapMs(bool long_wait_opt_in) {
  return long_wait_opt_in ? kConstructWaitLongCapMs
                          : kConstructWaitCapMs;
}
inline bool DecideConstructWait(bool xma_on, bool decoder_exists,
                                bool no_wait_escape,
                                int64_t elapsed_ms,
                                int64_t cap_ms = kConstructWaitCapMs) {
  return xma_on && !decoder_exists && !no_wait_escape &&
         elapsed_ms < cap_ms;
}

// ---- Early XMA construction after first present (work695 audit) ----------
// 694's alloc-wait only rescues voices created after accepted registration
// made Setup imminent. Voices created between the first present and the
// guest's later re-registration (673 run 1: ~11 s in, after presents) still
// got AllocateContext 0 and stay dead. The boot refusal now only stores the
// AudioSystem pointer (atomics, no construction - 686 lesson); the vblank
// host thread requests construction+Setup once presents > 0, i.e. after the
// guest created its device and is presenting, past the proven boot-refusal
// point. From that request on, 694's wait makes Setup imminent for any
// AllocateContext in the window. Voices allocated before the first present
// are NOT rescued (residual, named). Escape
// tw2-xma-no-early-construct.txt restores construction at accepted
// registration only.
inline bool DecideEarlyXmaConstruct(bool xma_on, uint64_t presents,
                                    bool have_system, bool decoder_exists,
                                    bool construct_requested, bool setup_done,
                                    bool no_early_escape) {
  return xma_on && presents > 0 && have_system && !decoder_exists &&
         !construct_requested && !setup_done && !no_early_escape;
}

// ---- Boot-born voice-pool resurrection (work746) ---------------------------
// work695 rescues voices created after the first present. Voices created
// at XAudio init, in the same boot moment as the refused boot client and
// before any present, still get AllocateContext 0 (or NO_MEMORY from the
// archive's null-slot check, never reaching the wrapper) and a voice
// created on that answer is never resurrected when Setup lands later -
// work736's ranked silence mechanism for the Audio-On intro. The 685
// lesson was construction on the GUEST thread before CreateDevice; this
// slice instead spawns a one-shot HOST thread at the boot refusal that
// constructs + Setups while the guest thread returns from the refusal
// immediately, and AllocateContext treats the spawn as Setup-imminent so
// a pool created in the window waits (existing bounded cap/cooldown/
// lifetime budget) instead of dying. If construction/Setup hangs, it
// hangs on the detached host thread and the guest wait times out to the
// exact 694 answer; boot is delayed at most by the alloc-wait budget.
// Escape tw2-xma-no-boot-construct.txt restores the presents>0 gate.
inline bool DecideBootXmaConstruct(bool xma_on, bool already_spawned,
                                   bool decoder_exists, bool setup_done,
                                   bool no_boot_construct_escape) {
  return xma_on && !already_spawned && !decoder_exists && !setup_done &&
         !no_boot_construct_escape;
}
// The boot thread keeps driving construct/Setup until Setup lands or this
// bound expires; after it, the vblank early-construct and accepted-
// registration paths own recovery exactly as at 694.
inline constexpr int64_t kBootXmaConstructBoundMs = 30000;

// ---- Movie finish watchdog, status != 5 (work746 audit) --------------------
// EvaluateFinishWatch and the watchdog both gate on player status == 5
// (tw2de_usm_ffmpeg.cpp), so a player that was playing (status 5,
// pictures produced), then left 5 for a non-done status while pictures
// and '@SFV' flow both stopped, is never force-finished: the work736
// blind spot behind "intro plays, then black". This decider only fires
// for that proven shape - entered 5, produced >=1 picture, no picture
// progress and no SFV flow for the full stall window, out of status 5
// for at least the stage-1 grace, status in 1..6 (0 = uninitialised,
// 7 = done, neither is touched) - and reuses the two-stage finish:
// CRI/bb8 status -> 7 first, player -> 7 only if still stuck after the
// grace. A movie still producing pictures (menu loop) is never
// touched; SFV flow without pictures no longer protects it (work750). Escape
// tw2-movie-no-finish-nonfive.txt restores the status==5-only watch.
inline StallAction DecideStalledNonFive(uint32_t status,
                                        uint64_t since_entry_pictures,
                                        int64_t no_progress_ms,
                                        int64_t /*sfv_age_ms*/,
                                        int64_t left_status5_ms,
                                        int written_stage,
                                        bool stage1_wrote,
                                        int64_t stage_age_ms,
                                        uint64_t pictures_since_stage1,
                                        bool no_finish_escape) {
  if (no_finish_escape || status == 0 || status >= 7)
    return StallAction::kNone;
  // work790: mirror DecideStall's stage-1 handling, which this decider
  // lacked. Pictures resuming after stage 1 cancel the escalation
  // (before, the stage stayed armed and a later stall jumped straight
  // to kFinishPlayer with no fresh stage 1 or grace); a stage 1 that
  // wrote nothing escalates at once instead of after a grace that the
  // caller's 30 s watch clear could pre-empt. Stage handling precedes
  // the stall gates so a resumed movie cancels even though
  // no_progress/left_status5 no longer qualify.
  if (written_stage >= 2)
    return StallAction::kNone;
  if (written_stage == 1 && pictures_since_stage1 > 0)
    return StallAction::kCancelStage;
  if (no_progress_ms < 8000 || left_status5_ms < 8000)
    return StallAction::kNone;
  if (written_stage == 1)
    return (!stage1_wrote || stage_age_ms >= 5000)
               ? StallAction::kFinishPlayer
               : StallAction::kNone;
  if (since_entry_pictures < 1)
    return StallAction::kNone;
  // work750: mirror DecideStall - SFV flow does not protect a player
  // that already produced pictures; SFV without pictures for 8 s+ is
  // not health. (The since_entry gate above makes sfv_age_ms
  // informational only; it stays in the signature for the log line.)
  return StallAction::kFinishCri;
}

// ---- USM chunk-id selection (work837) --------------------------------------
// The chunk-reader hook reads the chunk id before and after the guest
// callee. It trusted the after-value only for '@SFV'/'@SFA'/'CRID' and
// otherwise fell back to the before-value - the PREVIOUS chunk's id when
// the callee fills the header. Any other CRI chunk type following a video
// chunk was therefore classified '@SFV' and its payload fed to FFmpeg as
// video (and following an audio chunk it inflated the '@SFA'/ADX census
// and refreshed last_sfa, defeating the work752 starvation split). CRI
// chunk ids are ASCII fourccs, so a changed, printable after-value is the
// callee's header and wins whatever type it names; an unchanged or
// non-printable after-value keeps the before-value (caller pre-filled,
// callee did not touch it). Escape tw2-usm-legacy-chunk-id.txt restores
// the known-ids-only selection.
inline bool IsAsciiChunkId(uint32_t id) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    const uint32_t c = (id >> shift) & 0xFFu;
    if (c < 0x20u || c > 0x7Eu) return false;
  }
  return true;
}
inline uint32_t DecideChunkId(uint32_t id_before, uint32_t id_after,
                              bool legacy_escape) {
  const bool after_known = id_after == 0x40534656u /* '@SFV' */ ||
                           id_after == 0x40534641u /* '@SFA' */ ||
                           id_after == 0x43524944u /* 'CRID' */;
  if (after_known) return id_after;
  if (!legacy_escape && id_after != id_before && IsAsciiChunkId(id_after))
    return id_after;
  return id_before;
}

// ---- work1002: ADX PCM + XMA slot timing census (work996 design) -------
// 698's log could not split the unobserved span '@SFA' chunk ->
// guest ADX decode -> PCM voice -> mixer SubmitFrame -> AAudio,
// and its sfa-bytes total (32,516,952 for 270 pictures, ~67x the
// ~54 KB/s stereo-48k ADX rate) was misread as flow when the
// magnitude says demux over-read against a non-consuming voice.
// Census: one [audio996] line at 1 Hz for the first 30 s after
// the first accepted registration (the intro window), then the
// existing ~10 s pump stats own it. Log-only; escape
// tw2-audio-no-996-census.txt. Kill thresholds pre-committed in
// work996: sfa rate >200 KB/s sustained while pictures advance =
// over-read proven; submitted >=150/s + PCM peak 0 for >=5 s =
// dead voices/silent mixer; PCM peak >0.01 + consumed advancing +
// silent on device = AAudio route/volume.
inline constexpr int64_t kAudio996CensusWindowMs = 30000;
inline constexpr int64_t kAudio996CensusPeriodMs = 1000;
// work1017b: the 30 s window used to end the census outright, so a
// freeze landing after it (late accepted registration, long intro,
// post-intro transition) got only the ~10 s pump stats, which carry
// none of the PCM/SFA/XMA fields. Past the window the census keeps
// the pump-stats cadence instead of stopping: same escape, bounded
// log rate, no behaviour change.
inline constexpr int64_t kAudio996CensusLatePeriodMs = 10000;
inline bool DecideAudio996Census(int64_t now_ms, int64_t accepted_ms,
                                 int64_t last_census_ms,
                                 bool no_census_escape) {
  if (no_census_escape || accepted_ms <= 0 || now_ms < accepted_ms)
    return false;
  const int64_t period_ms =
      now_ms - accepted_ms > kAudio996CensusWindowMs
          ? kAudio996CensusLatePeriodMs
          : kAudio996CensusPeriodMs;
  return last_census_ms <= 0 || now_ms - last_census_ms >= period_ms;
}

// '@SFA' payload rate vs the ADX expectation (18-byte frame =
// 32 samples/channel; stereo 48 kHz = 54,000 B/s). The healthy
// band is wide (mono/44.1k/container overhead unknowns); only the
// over-read verdict is load-bearing, at >200 KB/s (~3.7x stereo).
enum class SfaRate { kUnknown, kLow, kHealthy, kOverRead };
inline SfaRate DecideSfaRate(uint64_t bytes_delta, int64_t dt_ms) {
  if (dt_ms <= 0) return SfaRate::kUnknown;
  const uint64_t rate = bytes_delta * 1000 / static_cast<uint64_t>(dt_ms);
  if (rate > 200000) return SfaRate::kOverRead;
  if (rate >= 20000) return SfaRate::kHealthy;
  return SfaRate::kLow;
}
// work1023c: the fixed thresholds above assume ONE stereo 48 kHz
// ADX track, but a USM carries several audio tracks (CRI audio
// track numbers 00-31; TW2 movies carry language tracks) and a
// track can be 5.1. The census summed every '@SFA' chunk's full
// len (payload header + padding + header/seek/end chunks too)
// across all tracks, so 4 healthy stereo language tracks read
// 216 KB/s = OVERREAD, and one healthy 5.1 track (162 KB/s)
// plus header/padding crossed 200 KB/s the same way: the
// over-read kill gate could convict a healthy demuxer, and
// frame_time_last oscillated between tracks at one media time.
// Rate is now judged on the primary (first stream) track's
// stream-payload bytes only (len-offset-padding, see census
// fields), against the latched ADX shape when it latched on
// that same track. ADX frame = 18 bytes/channel/32 samples.
// Stereo 48 kHz reproduces the old thresholds (expected
// 54,000; over >199,800; healthy >=19,980).
inline int64_t DecideAdxExpectedBytesPerSec(int64_t channels,
                                            int64_t sample_rate) {
  if (channels < 1 || channels > 8 || sample_rate < 8000 ||
      sample_rate > 96000)
    return 0;
  return sample_rate * channels * 18 / 32;
}
inline SfaRate DecideSfaRateForExpected(uint64_t bytes_delta,
                                        int64_t dt_ms,
                                        int64_t expected_bps) {
  if (expected_bps <= 0) return DecideSfaRate(bytes_delta, dt_ms);
  if (dt_ms <= 0) return SfaRate::kUnknown;
  const uint64_t rate = bytes_delta * 1000 / static_cast<uint64_t>(dt_ms);
  const uint64_t expected = static_cast<uint64_t>(expected_bps);
  if (rate * 10 > expected * 37) return SfaRate::kOverRead;
  if (rate * 100 >= expected * 37) return SfaRate::kHealthy;
  return SfaRate::kLow;
}
inline uint32_t DecideSfaChannelBit(uint32_t channel) {
  return channel < 32 ? (uint32_t(1) << channel) : 0;
}

// Guest PCM frame classification at SubmitFrame (pre-gain channel
// peak, so panel volume cannot mask a live voice): silent = the
// mixer submitted exact zeros (dead voice / no ADX PCM), faint =
// nonzero under the work996 audibility threshold, audible above.
// work1008: RMS audibility threshold. Stereo sine peak 0.01 in a
// 6-channel frame has RMS ~0.0041, so 0.003 keeps faint sustained
// voices above dither. One frame's RMS does NOT split a click
// (one full-scale sample: RMS 0.026, crest 39) from loud audio;
// persistence does: rms-audible frames tracking scanned over
// seconds = sustained PCM, a handful = clicks/DC steps.
inline bool DecidePcmRmsAudible(float rms) { return rms > 0.003f; }
enum class PcmFrameKind { kSilent, kFaint, kAudible };
inline PcmFrameKind DecidePcmFrameKind(float channel_peak) {
  if (!(channel_peak > 0.0f)) return PcmFrameKind::kSilent;  // 0/NaN
  return channel_peak > 0.01f ? PcmFrameKind::kAudible
                              : PcmFrameKind::kFaint;
}

// work1038d: classify one AAudio data-callback buffer by the peak
// actually written into it (post-ring, post-gain, underrun zeros
// included). Same 0.01 bar as DecidePcmFrameKind so guest-PCM
// audible and callback audible are directly comparable; NaN/0 is
// silent, never audible. Census only.
inline bool DecideCallbackAudible(float callback_peak) {
  return callback_peak > 0.01f;
}

// Census snapshots shared across TUs (renut_host_glue.cpp reads,
// tw2_audio_output.cpp / tw2de_usm_ffmpeg.cpp fill). Plain POD so
// the extern "C" accessors need no header the partial tree lacks.
struct Audio996PcmCensus {
  uint64_t scanned = 0;   // SubmitGuestFrame calls that read PCM
  uint64_t silent = 0;
  uint64_t faint = 0;
  uint64_t audible = 0;
  int64_t first_audible_ms = 0;  // steady-clock ms, 0 = never
  int64_t last_audible_ms = 0;
  float peak = 0.0f;  // max pre-gain channel peak, capped for stats
  // work1008 refinement: peak alone cannot split sustained audio
  // from clicks/DC steps by persistence (both read "audible"), nor a
  // faint-but-real voice from dither. RMS over the same pre-gain
  // samples can: sustained intro RMS >> click RMS at equal peak.
  uint64_t rms_audible = 0;  // frames with pre-gain RMS > 0.003
  float rms_max = 0.0f;      // max per-frame pre-gain RMS, capped
  float master_gain = 0.0f;  // panel target at census read
  float applied_gain = 0.0f; // ramped gain actually applied
  float post_peak_max = 0.0f; // never-reset post-gain/downmix peak
  // work1017b unpriced-path fields (log-only):
  // Nonfinite guest samples are zeroed before the peak scan, so a
  // NaN/Inf mixer reads exactly like a silent one in every field
  // above; this total was only in the ~10 s heartbeat.
  uint64_t nonfinite = 0;
  // Per-channel audible-frame counts (channel peak > 0.01): the
  // max-over-channels peak cannot say whether the intro voice
  // landed in FL/FR, centre-only, rears, or LFE-only, and the
  // downmix weights those very differently. Order FL FR C LFE SL SR.
  uint64_t ch_audible[6] = {};
  // DC frames: |mean| over the frame above threshold. RMS+peak
  // both read "audible" for a DC offset that produces no intro
  // audio; persistence of dc_frames vs rms_audible splits it.
  uint64_t dc_frames = 0;
  float dc_max = 0.0f;  // max |frame mean|, capped
  // g_dropped conflated inactive/null, producer try-lock and ring
  // overrun; each names a different silence (restart gap vs two
  // producers vs device slower than guest).
  // work1021c: null was still folded into dropped_inactive even
  // while the output was active (SubmitGuestFrame's null branch
  // never checked Active()), so a null-submit mixer read as a
  // dead route in the split. Null is its own bucket now; the
  // four buckets partition g_dropped exactly.
  uint64_t dropped_inactive = 0;
  uint64_t dropped_trylock = 0;
  uint64_t dropped_overrun = 0;
  uint64_t dropped_null = 0;
  // AAudio presentation snapshot (pump thread, ~1 Hz): consumed is
  // callback frames including underrun silence, so it cannot prove
  // the HAL presented anything. frames_read/timestamp are the
  // endpoint's own counters; state/xrun/last_error/restart name a
  // disconnect the census previously only saw as "inactive".
  // -1 = unavailable (symbol absent, no stream, or never snapped).
  int64_t dev_state = -1;
  int64_t dev_xrun = -1;
  int64_t dev_frames_read = -1;
  int64_t dev_ts_frame = -1;
  int64_t dev_ts_result = -1;  // AAudio result of getTimestamp
  int64_t dev_snap_age_ms = -1;
  int64_t dev_last_error = 0;  // 0 none, -1 failure with no AAudio
                               // code (dlopen/negotiated shape),
                               // else the AAudio result (work1020c)
  uint64_t dev_restarts = 0;   // total reopen attempts, never reset
                               // (work1020c; the restart budget is
                               // a separate, resettable counter)
  uint64_t bad_callbacks = 0;
  uint64_t credit_timeouts = 0;
  // work1030c: AAudio callbacks from a closed/superseded stream
  // generation, neutralised by the stale-callback guard (see
  // DecideStaleAaudioCallback). Never reset; >0 proves the
  // late-callback shape was live on device.
  uint64_t stale_data_callbacks = 0;
  uint64_t stale_error_callbacks = 0;
  // work1032c: AAudio lifecycle calls on the pump/clock thread
  // (see DecideLifecycleStall). Never reset; stalls>0 with a
  // large max-ms proves the clock thread itself was parked in
  // audioserver, not in guest code.
  uint64_t lifecycle_stalls = 0;
  int64_t lifecycle_max_ms = 0;
  int64_t lifecycle_last_ms = 0;
  // work1033c: ~1 Hz dev-snapshot getters on the pump thread
  // (see DecideHostCallStall). Never reset.
  uint64_t snapshot_stalls = 0;
  int64_t snapshot_max_ms = 0;
  // work1034c: deferred submit-heartbeat log drain (pump thread,
  // between rounds; see DecideSubmitLogHeartbeat). Never reset.
  uint64_t submit_log_stalls = 0;
  int64_t submit_log_max_ms = 0;
  uint64_t submit_log_coalesced = 0;
  // work1038d: content actually written into the AAudio data-
  // callback buffer. Guest PCM audible + post_peak_max (counted
  // even for dropped frames) + consumed/underrun + dev
  // frames-read could all read healthy while the ring handed the
  // callback silence/stale frames, indistinguishable from a dead
  // route/volume. Never reset; last_audible 0 = never.
  uint64_t cb_callbacks = 0;   // valid data callbacks served
  uint64_t cb_audible = 0;     // buffer peak > 0.01
  uint64_t cb_silent = 0;      // buffer peak <= 0.01 (incl. underrun)
  float cb_peak_max = 0.0f;    // max buffer peak, capped for stats
  int64_t cb_last_audible_ms = 0;
  // work1039c: callbacks that passed the work1030c entry stale
  // check, were preempted, and only became stale mid-callback
  // (generation retired / head moved by drain or the next
  // stream's callback before publish). Entry-stale counts above
  // cannot name this leg; these publishes are now refused.
  // Never reset.
  uint64_t stale_mid_data_callbacks = 0;
  uint64_t stale_mid_error_callbacks = 0;
  // work1040c: error callbacks that landed before the stream
  // was ever active (disconnect in OPEN/STARTING, between
  // openStream and activation). Before work1040c the generation
  // was only published before requestStart, so these read as
  // stale and were dropped: StartOnce then activated a
  // disconnected stream and only the no-consumption watchdog
  // (2 s start grace) retired it. Never reset; >0 prices the
  // leg, =0 with restarts >0 leaves it dormant.
  uint64_t early_error_callbacks = 0;
};
struct Audio996UsmCensus {
  uint64_t chunk_reads = 0;
  uint64_t sfv_chunks = 0;
  uint64_t sfa_chunks = 0;
  uint64_t sfa_bytes = 0;
  uint64_t sfa_empty = 0;    // '@SFA' with null payload / zero len
  uint64_t sfa_len_max = 0;  // largest single '@SFA' len seen
  // Same payload pointer + len as the previous '@SFA'. Weak
  // signal alone (a reused chunk buffer inflates it in health);
  // load-bearing only with rate + len_max: OVERREAD + repeats
  // tracking sfa_chunks = re-read shape, OVERREAD + len_max huge
  // + repeats low = capacity/remainder len shape. No payload
  // deref: census must never fault on a guest pointer.
  uint64_t sfa_repeats = 0;
  uint64_t other_chunks = 0;
  uint64_t pictures = 0;
  int64_t sfa_age_ms = -1;
  int64_t picture_age_ms = -1;
  // work1017b: '@SFA' payload-header census. Every prior field
  // counts chunk-reader bytes; none reads the 24-byte USM payload
  // header (payload_offset/padding/channel/payload_type/
  // frame_time/frame_rate) or the ADX header in the first
  // header-type chunk, so codec identity (ADX vs HCA), channel
  // count, sample rate, encryption flag and total samples were
  // assumed, never observed, and sfa_bytes mixed stream, header,
  // seek, section-end and padding bytes into the rate verdict.
  // frame_time is CRI's own media timestamp and frame_rate its
  // scale (work1019b: FFmpeg usmdec discards frame_time and
  // falls back to rate = frame_rate/100, so media seconds are
  // frame_time*100/frame_rate if that scale holds for audio --
  // unproven on device; judge frame_time deltas against wall
  // deltas at a constant frame_rate, never an absolute seconds
  // figure, until one log prices the scale). Bytes spinning
  // while frame_time stalls proves re-read at any scale.
  // Header fields are only trusted after
  // DecideSfaPayloadHeader validates the shape; a guest payload
  // that already strips the header lands in hdr_bad, named.
  uint64_t sfa_hdr_ok = 0;
  uint64_t sfa_hdr_bad = 0;
  uint64_t sfa_type_stream = 0;
  uint64_t sfa_type_header = 0;
  uint64_t sfa_type_end = 0;
  uint64_t sfa_type_seek = 0;
  uint64_t sfa_padding_bytes = 0;
  int64_t sfa_frame_time_last = -1;  // raw CRI units, stream chunks
  int64_t sfa_frame_time_max = -1;
  int64_t sfa_frame_rate_last = -1;
  int64_t first_sfa_ms = 0;  // steady-clock ms, 0 = never
  // Codec header from the first STREAM-type chunk(s), parsed
  // until it latches (work1019b: payload_type 1 is the '@UTF'
  // metadata table in FFmpeg's usmdec parse_chunk, never the
  // codec header; the ADX header is the first stream chunk's
  // payload, taken as extradata there). adx_magic is the
  // latched/stored codec header's first 4 bytes big-endian
  // (work1027c: paired with adx_magic_channel, see
  // NoteCodecMagic; 0x8000xxxx =
  // ADX, 0x48434100 = 'HCA\0'); the rest are -1 unless the ADX
  // magic and field ranges validate.
  int64_t adx_magic = -1;
  int64_t adx_encoding = -1;
  int64_t adx_block_size = -1;
  int64_t adx_channels = -1;
  int64_t adx_sample_rate = -1;
  int64_t adx_total_samples = -1;
  int64_t adx_version_flags = -1;  // bytes 0x12..0x13, flags 8/9 = encrypted
  // work1023c per-track split (see DecideSfaRateForExpected):
  // stream-payload bytes only (len-offset-padding, stream type),
  // total and for the primary (first stream) track, whose
  // frame_time is the one judged for stall; channel_mask names
  // every track seen in a valid header (bit = track number);
  // adx_channel/adx_magic_channel name which track the codec
  // latch / first magic came from, so a latch on another
  // language track is never read as the primary's codec.
  uint64_t sfa_stream_bytes = 0;
  uint64_t sfa_primary_stream_bytes = 0;
  int64_t sfa_primary_channel = -1;
  int64_t sfa_primary_frame_time_last = -1;
  uint32_t sfa_channel_mask = 0;
  int64_t adx_channel = -1;
  int64_t adx_magic_channel = -1;
  // work1025c HCA shape (see DecideHcaHeader): -1 unless the
  // latched codec header validated as HCA. adx_channel names the
  // track for either codec; these fields price the HCA expected
  // rate the fixed thresholds could not (1023c kill gate).
  int64_t hca_version = -1;
  int64_t hca_channels = -1;
  int64_t hca_sample_rate = -1;
  int64_t hca_block_size = -1;
  int64_t hca_block_count = -1;
  // work1024c per-movie epoch (see DecideSfaEpochReset): identity
  // fields above (primary track, channel mask, frame_time, codec
  // latch) describe the CURRENT movie only. They used to latch
  // for the process lifetime, so a second USM (post-intro movie,
  // logo, cutscene) was judged by the first movie's primary
  // track/codec: primary-rate low + primary-frame-time frozen
  // while total flow was healthy, channel-mask the union of both
  // movies (popcount kill gate void), and the codec attempts
  // already spent, so the new movie's ADX shape could never
  // latch. sfa_epoch counts 'CRID' headers seen (0 = none yet,
  // identity is then first-movie-or-stale, named by epoch 0);
  // cumulative byte/chunk totals never reset, so their deltas
  // stay readable across the boundary.
  uint64_t sfa_epoch = 0;
  uint64_t sfa_crid_chunks = 0;
  // work1026c: track whose VALIDATED shape (ADX fields or HCA
  // fmt) prices expected-rate; -1 = no shape yet. Distinct from
  // adx_channel (identity latch): a keyed-HCA magic latches
  // identity with no shape, and a shape can latch on a
  // non-primary language track while the primary is unpriced.
  int64_t codec_shape_channel = -1;
  // work1027c: '@SFA' variant chunk ids. REDkit's TW2 USM guide
  // names the unpacked audio tracks 40534641 (track 0, root
  // 5.1), 41534641 (track 1, Polish), 42534641, 44534641,
  // 48534641 -- i.e. track number in the chunk id's first byte
  // (0x40 + track) over 'SFA', whether that encoding is the
  // container's own or the demuxer's naming. FFmpeg usmdec
  // instead matches '@SFA' exactly and takes the track from
  // the payload header's channel byte. This census matched
  // '@SFA' exactly too, so if the guest chunk reader presents
  // variant ids, every language track landed in other_chunks:
  // channel_mask/primary/codec described the root track only
  // while 'other' grew unexplained, and the 1023c-1026c
  // multi-track readings could not tell root-only flow from
  // all-tracks flow. Count variant ids separately (mask bit =
  // track, epoch identity like channel_mask; totals cumulative)
  // without feeding them into sfa_*/primary/codec until a
  // device log proves the guest presents them as audio.
  uint64_t sfa_variant_chunks = 0;
  uint64_t sfa_variant_bytes = 0;
  uint32_t sfa_variant_mask = 0;
  // work1028c: 'CRID' reads with no payload/length (EOF poll
  // carrying a stale id, the work918 empty-'@SFV' shape). They
  // used to reset the epoch identity below exactly like a real
  // movie header; counted apart now, never an epoch boundary.
  uint64_t sfa_crid_empty = 0;
};

// USM payload header (24 bytes, big-endian fields): byte1 payload
// offset (0x18 in practice), bytes2-3 padding size, byte4 channel,
// byte7 payload type (0 stream, 1 header, 2 section_end, 3 seek),
// bytes8-11 frame_time, bytes12-15 frame_rate. Validation is
// deliberately strict: this census reads guest memory the chunk
// reader handed back, and a shape that does not validate is
// counted, never interpreted.
struct SfaPayloadHeader {
  bool valid = false;
  uint32_t payload_offset = 0;
  uint32_t padding_size = 0;
  uint32_t channel = 0;
  uint32_t payload_type = 0;
  uint32_t frame_time = 0;
  uint32_t frame_rate = 0;
};
inline uint32_t ReadBe32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline SfaPayloadHeader DecideSfaPayloadHeader(const uint8_t* p,
                                               uint32_t len) {
  SfaPayloadHeader h;
  if (p == nullptr || len < 24) return h;
  h.payload_offset = p[1];
  h.padding_size = (uint32_t(p[2]) << 8) | uint32_t(p[3]);
  h.channel = p[4];
  h.payload_type = p[7];
  h.frame_time = ReadBe32(p + 8);
  h.frame_rate = ReadBe32(p + 12);
  // work1021c: padding is trailing chunk bytes (FFmpeg usmdec
  // pkt_size = chunk_size - header - padding_size), so a header
  // whose offset+padding overruns the chunk has no payload at
  // all; it validated before, inflating padding_bytes and
  // trusting frame_time/codec bytes that are padding, not data.
  // work1023c: CRI audio track numbers run 00-31 (FFmpeg usmdec
  // keeps 256 stream slots); <16 rejected valid tracks 16-31
  // into hdr_bad with their frame_time/codec void.
  h.valid = h.payload_offset >= 24 && h.payload_offset <= len &&
            h.payload_type <= 3 &&
            h.payload_offset + h.padding_size <= len &&
            h.channel < 32;
  return h;
}
// ADX header at the payload start of a stream-type chunk: magic
// 0x8000, copyright offset BE16 +0x02 (header size = offset + 4,
// minimum 20, "(c)CRI" ends at header size), encoding +0x04
// (2 preset coefficients, 3 standard, 4 exponential scale; 0x10/
// 0x11 are AHX in the same wrapper, a different codec), block
// size +0x05 (18), bits +0x06 (4), channels +0x07, sample rate
// BE32 +0x08, total samples BE32 +0x0C, version/flags +0x12.
// Returns false (fields untouched by caller) unless magic and
// ranges validate; HCA or anything else is named by magic only.
// work1022c: encoding/block/bits/offset were unchecked, so an AHX
// stream (or any 0x8000-prefixed payload with plausible channels/
// rate) latched as ADX and the census named the wrong codec -
// the guest-decode expectation differs. FFmpeg adxdec validates
// encoding/block/bits and the "(c)CRI" tail when present; mirror
// that, accepting encoding 2/4 as ADX family (FFmpeg decodes
// only 3). Copyright tail checked only when the whole header is
// inside this chunk; a split header still latches on fields.
inline bool DecideAdxHeader(const uint8_t* p, uint32_t len,
                            Audio996UsmCensus* out) {
  if (p == nullptr || len < 20 || out == nullptr) return false;
  if (p[0] != 0x80 || p[1] != 0x00) return false;
  const uint32_t header_size =
      ((uint32_t(p[2]) << 8) | uint32_t(p[3])) + 4;
  if (header_size < 20) return false;
  if (p[4] != 2 && p[4] != 3 && p[4] != 4) return false;
  if (p[5] != 18 || p[6] != 4) return false;
  if (header_size <= len) {
    const uint8_t* tail = p + header_size - 6;
    if (tail[0] != '(' || tail[1] != 'c' || tail[2] != ')' ||
        tail[3] != 'C' || tail[4] != 'R' || tail[5] != 'I')
      return false;
  }
  const uint32_t channels = p[7];
  const uint32_t rate = ReadBe32(p + 8);
  if (channels == 0 || channels > 8 || rate < 8000 || rate > 96000)
    return false;
  out->adx_encoding = p[4];
  out->adx_block_size = p[5];
  out->adx_channels = static_cast<int64_t>(channels);
  out->adx_sample_rate = static_cast<int64_t>(rate);
  out->adx_total_samples = static_cast<int64_t>(ReadBe32(p + 12));
  out->adx_version_flags = (int64_t(p[0x12]) << 8) | int64_t(p[0x13]);
  return true;
}
// work1019b codec-header latch: FFmpeg usmdec parse_chunk treats
// payload_type 1 as the '@UTF' metadata table and takes the ADX
// header from the first payload_type 0 (stream) chunk as
// extradata, so the work1017b census parsing the header-type
// chunk could only ever read UTF bytes: adx-magic could never be
// 0x8000xxxx and its "magic != ADX => HCA/guest-decode rises"
// kill gate would have misconvicted a healthy ADX intro. Parse
// stream chunks instead, retrying a bounded number of times (the
// first stream payload may be a stripped/data chunk in the guest
// reader's shape), and latch only on a validated ADX header or a
// named HCA magic; an unlatched census after the cap says the
// guest payload shape is not FFmpeg's, fields void, not "not ADX".
inline constexpr int kCodecHeaderMaxAttempts = 8;
inline bool DecideCodecHeaderAttempt(bool latched, int attempts) {
  return !latched && attempts >= 0 &&
         attempts < kCodecHeaderMaxAttempts;
}
// work1025c: HCA tag bytes may carry the high bit (keyed/
// encrypted headers); FFmpeg's hca probe/demuxer and hcadec all
// compare tags under HCA_MASK 0x7f7f7f7f, never exact. The exact
// compare here meant a keyed HCA intro never latched: attempts
// burned per track, codec void all movie, expected-rate 0 and
// the OVERREAD gate back on fixed single-stereo thresholds --
// and adx-magic read e.g. 0xC8C3C180, which no kill gate named
// as HCA. Masked magic latches the identity; the fmt fields
// below price it only when they validate.
inline bool DecideHcaMagic(uint32_t magic) {
  return (magic & 0x7F7F7F7Fu) == 0x48434100u;  // 'HCA\0' masked
}
inline bool DecideCodecHeaderLatch(uint32_t magic, bool adx_valid) {
  return adx_valid || DecideHcaMagic(magic);
}
// HCA header (FFmpeg libavformat/hca.c): 'HCA\0' + version BE16
// + data_offset BE16 (> 8) + 'fmt\0' at +8 (tags masked as
// above), channels byte +12, sample rate BE24 +13, block_count
// BE32 +16, then 'comp' or 'dec\0' at +20 with block_size BE16
// at +24 (>= 8 there; capped at 4096 here = 1024 samples of
// stereo PCM16, beyond which the expected rate would mask any
// over-read). One block decodes 1024 samples (duration =
// 1024 * block_count there), so expected stream rate =
// block_size * sample_rate / 1024 (512 B block at 48 kHz =
// 24,000 B/s, under half the ADX stereo rate the fixed
// thresholds assume). Numeric fields are not masked in FFmpeg;
// only the tags are. Returns false (fields untouched) unless
// every range validates.
inline bool DecideHcaHeader(const uint8_t* p, uint32_t len,
                            Audio996UsmCensus* out) {
  if (p == nullptr || len < 26 || out == nullptr) return false;
  if (!DecideHcaMagic(ReadBe32(p))) return false;
  const uint32_t data_offset = (uint32_t(p[6]) << 8) | uint32_t(p[7]);
  if (data_offset <= 8) return false;
  if ((ReadBe32(p + 8) & 0x7F7F7F7Fu) != 0x666D7400u) return false;
  const uint32_t channels = p[12];
  const uint32_t rate =
      (uint32_t(p[13]) << 16) | (uint32_t(p[14]) << 8) | uint32_t(p[15]);
  const uint32_t block_count = ReadBe32(p + 16);
  const uint32_t chunk = ReadBe32(p + 20) & 0x7F7F7F7Fu;
  if (chunk != 0x636F6D70u && chunk != 0x64656300u) return false;
  const uint32_t block_size = (uint32_t(p[24]) << 8) | uint32_t(p[25]);
  if (channels == 0 || channels > 16 || rate < 8000 || rate > 96000 ||
      block_count == 0 || block_size < 8 || block_size > 4096)
    return false;
  out->hca_version = int64_t((uint32_t(p[4]) << 8) | uint32_t(p[5]));
  out->hca_channels = static_cast<int64_t>(channels);
  out->hca_sample_rate = static_cast<int64_t>(rate);
  out->hca_block_size = static_cast<int64_t>(block_size);
  out->hca_block_count = static_cast<int64_t>(block_count);
  return true;
}
inline int64_t DecideHcaExpectedBytesPerSec(int64_t block_size,
                                            int64_t sample_rate) {
  if (block_size < 8 || block_size > 4096 || sample_rate < 8000 ||
      sample_rate > 96000)
    return 0;
  return block_size * sample_rate / 1024;
}
// work1025c: AAudio dev-snapshot stamp. ResetDevSnapshot zeroes
// the stamp so snap-age reads -1 (unavailable), but
// WaitForCredit's null-stream branch reset and then stamped
// fresh unconditionally, so a dead/absent stream read
// snap-age ~0 beside all--1 fields -- a fresh-looking snapshot
// of nothing, against work1020c's stated contract. Stamp only
// a snapshot actually taken from a stream.
inline int64_t DecideDevSnapStampMs(bool has_stream, int64_t now_ms) {
  return has_stream ? now_ms : 0;
}
// work1024c: 'CRID' is the USM file header chunk (FFmpeg usmdec
// probes on it and parses the movie header from it), one per
// movie, before its '@SFV'/'@SFA' chunks. It is the epoch
// boundary for the census identity fields above. A guest reader
// that strips it simply never advances the epoch (behaviour =
// pre-1024c, epoch reads 0 and names that); a repeated 'CRID'
// (seek/restart of the same movie) re-arms identity for the
// re-read stream, whose first stream chunks carry the codec
// header again. Log-only: no guest/ring/voice state touched.
inline bool DecideSfaEpochReset(uint32_t chunk_id, uint32_t payload,
                                uint32_t len) {
  // work1028c: an empty read is not a movie header. '@SFV'
  // empty reads already do not stamp flow (work918) and '@SFA'
  // empty reads count sfa_empty without bytes/header, but the
  // 'CRID' branch had no payload/length guard at all: an EOF
  // poll carrying a stale 'CRID' id (callee filled nothing,
  // DecideChunkId keeps the before-value) reset primary track,
  // channel mask, frame_time, codec latch/attempts and
  // first_sfa, and advanced the epoch, every poll -- identity
  // could never latch and every census interval spanning a
  // poll read sfa-class epoch. A real 'CRID' header chunk
  // carries the '@UTF' movie header, payload and length both
  // nonzero; anything else is counted sfa_crid_empty instead.
  return chunk_id == 0x43524944u && payload != 0 && len != 0;
}
// work1028c: last_audible_ms was collected and copied into the
// census struct but never printed (the only unprinted census
// field): first-audible-rel says audible PCM happened once,
// not whether it was still happening at the freeze. At the
// late 10 s census cadence the audible total's delta is the
// only other split, and it cannot name WHEN inside the
// interval audible PCM stopped. Age -1 = never audible (or a
// stamp from the future, which cannot be aged honestly).
inline int64_t DecideLastAudibleAgeMs(int64_t now_ms,
                                      int64_t last_audible_ms) {
  if (last_audible_ms <= 0 || now_ms < last_audible_ms) return -1;
  return now_ms - last_audible_ms;
}
// work1028c: the boot-construction thread retried a throwing
// XmaDecoder ctor every 50 ms for its whole 30 s bound. The
// deferred consumer got bounded backoff for exactly this
// failure (work969: 2 s, then once a minute past the budget),
// but the boot thread calls MaybeConstructXma directly and
// bypassed it: a ctor throwing under boot memory pressure
// was re-entered ~600 times, churning allocation against the
// guest boot/intro it exists to rescue, while the census
// ctor start stamp kept advancing. Same recovery shape as
// the deferred consumer; first attempt immediate. Escape
// tw2-xma-boot-construct-no-backoff.txt restores the 50 ms
// retry in the caller.
inline bool DecideBootConstructRetry(int attempts_done,
                                     int64_t ms_since_last_failure) {
  if (attempts_done <= 0) return true;
  return DecideRecoveryRetry(attempts_done, ms_since_last_failure,
                             false);
}
// work1029c: the last-'@SFA' stamp is epoch identity exactly
// like first_sfa_ms (reset at 'CRID' since work1026c), but the
// epoch reset never cleared it: in a second movie (or a seek/
// restart re-read) sfa-age measured the PREVIOUS movie's last
// audio chunk until the new movie's first '@SFA' -- small and
// reading as flow if the previous movie ended recently, huge
// and reading as starvation after a long gap -- beside a
// first-sfa-rel of -99999 saying no audio chunk had arrived
// in this movie at all. The stamp is cleared with the epoch
// (caller); age of no stamp is -1, never a borrowed age.
// last_sfv/last_picture are deliberately untouched: the stall
// watchdog reads those, this stamp is census/log only.
inline int64_t DecideStampAgeMs(bool has_stamp, int64_t now_ms,
                                int64_t stamp_ms) {
  if (!has_stamp || now_ms < stamp_ms) return -1;
  return now_ms - stamp_ms;
}
// work1029c: Release/Block before Setup are stub answers on a
// context that cannot exist (AllocateContext only forwards
// after Setup, so every pre-Setup guest_ptr is the cached 0 /
// 0xFFFFFFFF or garbage), but unlike alloc-before-setup and
// write-before-setup they had no counter: release/block totals
// mixed stub answers with real decoder calls and
// invalid-context counted only the post-Setup guarded shape,
// so a voice pool born and torn down / polled before Setup
// read as real XMA activity with no bogus contexts. Count the
// pre-Setup stub shape apart (XMA-on only, like alloc/write
// before-setup; flag-off stub totals stay the known mode).
inline bool DecideXmaBeforeSetupStub(bool setup_done, bool xma_on) {
  return xma_on && !setup_done;
}
// work1024c: codec-header attempts are per track, not global.
// The 8-attempt budget used to be spent by whichever tracks
// streamed first: 8 data chunks of a track whose header was
// already consumed (or stripped) exhausted it, and the selected
// track's header chunk arriving after never parsed -- codec
// void for the whole movie, expected-rate 0, the OVERREAD gate
// back on fixed thresholds. Each track now gets its own budget;
// the latch itself stays first-success-wins and adx-ch names
// whose shape latched (1023c).
inline bool DecideCodecHeaderAttemptForTrack(bool latched,
                                             int attempts_for_track) {
  return DecideCodecHeaderAttempt(latched, attempts_for_track);
}
// work1026c: first-success-wins stopped ALL attempts, so the
// primary track could stay unpriced for the whole movie two
// ways: (a) its first stream chunks failed validation (split/
// stripped header, avail < 20) and a language track latched
// first -- expected-rate 0, and the fixed thresholds judge a
// healthy 5.1 primary (162 KB/s expected) OVERREAD above
// 200 KB/s, only 1.23x its real rate, inside demux burstiness;
// (b) a keyed-HCA magic latched identity on the primary with
// fmt unvalidated (1025c), burning the only chance to price
// it. Attempts now run until a validated shape sits on the
// PRIMARY track: before any identity latch every track may
// try (per-track budget), after it only the primary may, and
// a primary shape overwrites a non-primary one (never the
// reverse, and never over a primary shape). Log-only.
inline bool DecideCodecHeaderAttemptForPrimary(
    bool shape_on_primary, bool identity_latched, bool is_primary,
    int attempts_for_track) {
  if (!DecideCodecHeaderAttempt(false, attempts_for_track))
    return false;
  if (shape_on_primary) return false;
  if (identity_latched && !is_primary) return false;
  return true;
}
inline bool DecideCodecShapeStore(bool shape_seen,
                                  bool shape_on_primary,
                                  bool is_primary) {
  if (shape_on_primary) return false;
  return !shape_seen || is_primary;
}
// work1027c: variant '@SFA' chunk id -> track number, or -1.
// Low 24 bits must be 'SFA'; first byte 0x41..0x5F encodes
// tracks 1..31 (0x40 is '@SFA' itself, track 0, handled by
// the exact match; CRI audio tracks run 00-31). Anything
// else is another chunk type, not a variant.
inline int64_t DecideSfaVariantTrack(uint32_t chunk_id) {
  if ((chunk_id & 0x00FFFFFFu) != 0x00534641u) return -1;  // 'SFA'
  const uint32_t first = chunk_id >> 24;
  if (first < 0x41u || first > 0x5Fu) return -1;
  return static_cast<int64_t>(first - 0x40u);
}
// work1027c: adx_magic/adx_magic_channel are a pair -- the
// log prints them side by side to name which track the codec
// magic came from. The first attempt set both, but the
// store-shape and identity-latch overwrites (1026c attempts
// continuing past the first latch) set only the magic, so a
// primary shape stored after a language track's first attempt
// printed the primary's magic beside the language track's
// number. Every magic store goes through here so the pair
// can never split.
inline void NoteCodecMagic(int64_t* magic, int64_t* magic_channel,
                           uint32_t new_magic, uint32_t channel) {
  if (magic == nullptr || magic_channel == nullptr) return;
  *magic = static_cast<int64_t>(new_magic);
  *magic_channel = static_cast<int64_t>(channel);
}
// DC-frame decider (see Audio996PcmCensus::dc_frames). Mean is
// over all 6 channels, so stereo DC of 0.03 or centre DC of 0.06
// already crosses 0.01; sustained audio mean stays near zero.
inline bool DecidePcmDcFrame(float frame_mean) {
  return frame_mean > 0.01f || frame_mean < -0.01f;
}

// ---- work1013c: construct/Setup must not block vblank/pump ------------
// 698 proved ctor+slot-install did not land inside either 500 ms
// construct cap (work987/996): the ctor, held under
// g_xma_construct_mutex on the boot thread, is multi-second or
// starved. But the deferred-construct consumer also runs on the
// vblank thread (Tw2AudioMaybeStartPump, before the guest vblank
// callback is delivered) and on the pump thread (stats backstop),
// and it took that same mutex with a blocking lock_guard. The
// early-construct path guarantees the collision: boot refusal
// spawns the boot thread (direct construct, no request sequence),
// first present makes DecideEarlyXmaConstruct fire a request, and
// the same vblank tick's deferred consumer then parks the vblank
// thread on the mutex for the ctor's remainder - guest vblank
// delivery, pump dwell/timeout evaluation, census and Setup
// driving all stop behind it, which is one proven-shape route to
// "no present advance for 2 s after accepted registration" (pump
// timeout-start, work996) without the guest itself stalling.
// Likewise MaybeSetupXma runs on whichever caller wins the
// in-progress exchange: after the vblank consumer unblocks (or
// constructs itself), the same tick can run Setup's 320-context
// allocation on the vblank thread, and the pump backstop can run
// it on the mixer-clock thread. The boot thread exists exactly to
// own this work; while it is inside its bound, vblank/pump only
// try the construct mutex and defer Setup to it. Past the bound
// (or no boot thread) the old vblank/pump driving is the fallback
// and is unchanged. Escapes restore the blocking shapes for A/B.
inline bool DecideDeferSetupToBootThread(bool boot_spawned,
                                         bool setup_done,
                                         int64_t now_ms,
                                         int64_t boot_deadline_ms,
                                         bool setup_on_caller_escape) {
  return boot_spawned && !setup_done && !setup_on_caller_escape &&
         boot_deadline_ms > 0 && now_ms < boot_deadline_ms;
}
// A contended try-lock is neither success nor a ctor failure: the
// request stays pending, no retry backoff is armed, and the next
// tick re-tries. Only a real ctor throw arms the bounded retry.
enum class ConstructOutcome { kDone, kFailed, kContended };
inline bool ConstructRequestConsumed(ConstructOutcome outcome) {
  return outcome == ConstructOutcome::kDone;
}
inline bool ConstructFailureArmsRetry(ConstructOutcome outcome) {
  return outcome == ConstructOutcome::kFailed;
}
// work1030c: AAudio callbacks carry no stream identity in this
// port (user_data was nullptr, both callbacks ignored the stream
// argument), but AAudio does not guarantee callbacks stop when
// requestStop/close return: Chromium's AAudio wrapper documents
// error callbacks already in flight on binder/routing threads
// running after AAudioStream_close() returns (crbug 1183255 /
// 574907318, mitigated there by delaying helper destruction),
// and data callbacks continuing after requestStop on older
// Android. Here the globals are the user_data, so a late
// callback cannot dangle -- it does worse, it acts: a stale
// error callback set error_pending + last_error against the
// NEXT stream (StartOnce success never cleared pending), so
// the pump stopped a healthy reopen and burned restart budget;
// a stale data callback from a wedged stream consumed ring
// frames into the dead stream's buffer, counted consumed/
// underrun and refreshed last_consumed, masking the new
// stream's no-consumption watchdog. Each stream now gets a
// generation token as user_data, published as current before
// requestStart and cleared before requestStop/close; a
// callback whose generation is not current is stale: data
// returns STOP without touching ring/consumed, error is
// counted and dropped. Escape
// tw2-audio-no-stale-callback-guard.txt restores acting on
// every callback exactly as before.
inline bool DecideStaleAaudioCallback(uint64_t callback_generation,
                                      uint64_t current_generation,
                                      bool guard_enabled) {
  return guard_enabled &&
         (callback_generation == 0 ||
          callback_generation != current_generation);
}

// work1039c: the work1030c guard was entry-only, so a callback
// that entered while current and was preempted before publishing
// still acted after StopAndDisable retired its generation and a
// reopen published the next one: a mid-flight error callback set
// the plain error_pending bool against the healthy new stream
// (pump stops it, restart budget burned), and a mid-flight data
// callback stored its snapshot head over the new stream's head
// (replay/regression), counted consumed/underrun and refreshed
// last_consumed (start-grace/watchdog masking, cb1038 tallying a
// dead stream's buffer as current). Chromium's in-flight error
// callback precedent (above) is exactly a callback already
// running when close returns, not one starting after it.
// Error pending is now one packed atomic (generation<<1 |
// pending): publishing is a CAS that only lands while the packed
// generation is still the callback's own and still current, so
// a preempted publish either CAS-fails against the reopen's
// packed value or re-reads and refuses -- no interleaving sets
// pending for a superseded generation. Data publish rechecks
// staleness and CASes head from its entry snapshot, so a head
// moved by the restart drain or the next callback is never
// regressed and the refused publish counts nothing. Residual,
// named: a data callback preempted between the recheck and the
// head CAS on an empty ring (drain leaves head unchanged) can
// still count consumed/last_consumed once; head itself cannot
// regress. Escape tw2-audio-no-stale-callback-guard.txt restores
// the entry-only/plain-bool behaviour exactly.
// work1040c: the error CODE rides in the same packed atomic
// (generation<<33 | pending<<32 | uint32 code; generations are
// per-start counters, nowhere near 2^31). It used to be a
// separate atomic stored after the publish CAS landed, so a
// callback preempted between publish and store wrote its code
// over the reopen that replaced its stream -- census
// last-error and the StopAndDisable line then named the dead
// stream's disconnect against a healthy route, the exact
// mis-attribution work1039c removed for pending itself. One
// CAS now publishes pending+code together or neither; a
// second error for an already-pending generation keeps the
// first code (the disconnect that killed the stream, not a
// follow-on invalid-state). Failure paths with no live
// generation pack generation 0 with their code, so census
// last-error still names why the last start failed.
inline uint64_t PackErrorState(uint64_t generation, bool pending,
                               int32_t code = 0) {
  return (generation << 33) | (pending ? (1ull << 32) : 0ull) |
         static_cast<uint64_t>(static_cast<uint32_t>(code));
}
inline uint64_t ErrorStateGeneration(uint64_t packed) {
  return packed >> 33;
}
inline bool ErrorStatePending(uint64_t packed) {
  return ((packed >> 32) & 1u) != 0;
}
inline int32_t ErrorStateCode(uint64_t packed) {
  return static_cast<int32_t>(static_cast<uint32_t>(packed));
}
// work1040c: StartOnce success clears the previous code only
// by CAS while this generation is armed and not pending; a
// plain store could land after an early error publish (below)
// and erase pending+code for a disconnected stream.
inline bool DecideClearErrorCode(uint64_t packed,
                                 uint64_t generation) {
  return generation != 0 &&
         ErrorStateGeneration(packed) == generation &&
         !ErrorStatePending(packed);
}
// work1040c: an error publish that lands while the output was
// never active is the pre-activation leg (see census field).
inline bool DecideEarlyErrorCallback(bool published, bool active) {
  return published && !active;
}
inline bool DecideErrorPublish(uint64_t packed_generation,
                               uint64_t callback_generation,
                               uint64_t current_generation,
                               bool guard_enabled) {
  if (!guard_enabled) return true;
  return callback_generation != 0 &&
         packed_generation == callback_generation &&
         current_generation == callback_generation;
}
inline bool DecideErrorPending(uint64_t packed,
                               uint64_t current_generation,
                               bool guard_enabled) {
  if (!ErrorStatePending(packed)) return false;
  if (!guard_enabled) return true;
  return current_generation != 0 &&
         ErrorStateGeneration(packed) == current_generation;
}
inline bool DecideDataPublish(bool stale_at_publish,
                              uint64_t entry_head,
                              uint64_t head_at_publish,
                              bool guard_enabled) {
  if (!guard_enabled) return true;
  return !stale_at_publish && head_at_publish == entry_head;
}

}  // namespace tw2_audio_clock
