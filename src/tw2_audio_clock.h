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
  return ms_since_last_failure >= retry_due_ms - kAllocWaitCapMs;
}
inline bool DecideAllocWait(bool xma_on, bool setup_done,
                            bool setup_imminent, bool no_wait_escape,
                            bool on_setup_or_pump_thread,
                            int64_t ms_since_last_timeout,
                            uint64_t timeouts_so_far) {
  if (!xma_on || setup_done || !setup_imminent || no_wait_escape ||
      on_setup_or_pump_thread)
    return false;
  if (timeouts_so_far >= kAllocWaitMaxTimeouts) return false;
  return ms_since_last_timeout < 0 ||
         ms_since_last_timeout >= kAllocWaitTimeoutCooldownMs;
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

}  // namespace tw2_audio_clock
