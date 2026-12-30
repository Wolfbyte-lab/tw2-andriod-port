// tw2de (2026-12-29, audio output slice): real AAudio output device behind
// tw2-audio-output.txt. Design + audit: hidden_files/audio-impl/README.md.
//
// Thread contract (the 582/583 lesson, do not break it):
//  - Start()/StopAndDisable() run ONLY on the audio pump thread, never in
//    RegisterClient (guest thread, publish-before-alloc) and never in the
//    AAudio callbacks. A hung/failed open therefore cannot wedge guest
//    registration or drawing; it just leaves the silent virtual clock.
//  - SubmitGuestFrame() is the producer. It never blocks, allocates or
//    waits: downmix into a stack buffer, one try-lock, copy into a
//    lock-free SPSC ring or drop the frame and count it.
//  - The AAudio data callback is the consumer. It never locks, allocates,
//    logs or calls guest code: copy ring -> device buffer, silence on
//    underrun, publish consumption, wake the pump.
//  - Pacing: in steady state the pump waits for device consumption
//    (ring occupancy below target), not for a wall-clock deadline. The
//    wall clock remains only as (a) anti-spin when a round submitted
//    nothing and (b) fallback when the device stops consuming, so audio
//    can never stall the guest clock.
#pragma once

#include <cstdint>

namespace tw2_audio_output {

// One guest quantum: 256 samples at 48 kHz, 6 channels (FL FR C LFE SL SR),
// planar big-endian float in guest memory (ReXGlue/Xenia frame shape;
// first-frame channel-peak logs verify content/order on device).
inline constexpr int kSampleRateHz = 48000;
inline constexpr int kFramesPerQuantum = 256;
inline constexpr int kGuestChannels = 6;

// Pump thread only. Opens + starts the AAudio stream (dlopen'd, so no
// link-time libaaudio dependency and no minSdk floor). Returns false on
// any failure; caller keeps the silent virtual clock. Idempotent while
// tried; MaybeRestart is the bounded retry path after a failure.
bool Start();

// Pump thread only. Stops + closes the stream and disables output
// (error/disconnect/no-consumption fallback). Idempotent. Never call
// from an AAudio callback. Not permanent any more: MaybeRestart below
// reopens a bounded number of times, because a route change or a
// backgrounding during a loading stall used to silence the session.
void StopAndDisable(const char* why);

// Pump thread only, once per round. If output was tried and is now
// inactive (open failure or StopAndDisable), reopens it after a
// backoff, at most kMaxRecoveryAttempts times, draining stale ring
// audio first. Cheap no-op while active/never tried/escape set
// (tw2-audio-no-restart.txt, decided by the caller). Returns Active().
bool MaybeRestart(bool no_restart_escape);

// Downmix master gain (default 0.6). Set once from the pump thread
// before Start(); clamped to [0, 1.5]. Guest per-voice volume is the
// mixer's own business - this only scales the 6ch->stereo downmix.
void SetMasterGain(float gain);

// Pump thread only, before Start(). Default soft-clips the downmix
// above 0.9 (dialogue intelligibility); true restores hard clamp
// (tw2-audio-hard-clamp.txt, decided by the caller).
void SetHardClamp(bool hard_clamp);

// Stereo frames buffered right now, no side effects (GetStats resets
// the peak window, so the pump's pacing check must not use it).
uint64_t Occupancy();

// True only after the stream actually started. SubmitFrame drops
// samples exactly as before while this is false.
bool Active();

// Set by the AAudio error callback / no-consumption watchdog. The pump
// polls this once per round and does the close itself.
bool ErrorPending();

// Producer entry from AudioSystem::SubmitFrame. guest_samples points at
// kFramesPerQuantum * kGuestChannels big-endian floats, or nullptr.
// Non-blocking; drops + counts on overrun or inactive output.
void SubmitGuestFrame(const uint8_t* guest_samples);

// Pump pacing. Call once per pump round instead of the wall-clock sleep.
// Returns true when the round was device-paced (caller skips its
// sleep_until and resyncs its schedule), false when the caller should
// run the existing virtual-clock schedule (output inactive/disabled,
// previous round submitted nothing, or device stopped consuming).
bool WaitForCredit(int64_t period_ns, bool last_round_submitted);

struct Stats {
  uint64_t submitted_frames = 0;   // guest quanta accepted into the ring
  uint64_t dropped_frames = 0;     // guest quanta dropped (overrun/inactive)
  uint64_t consumed_frames = 0;    // stereo frames the device asked for
  uint64_t underrun_frames = 0;    // of those, filled with silence
  uint64_t credit_timeouts = 0;    // pump proceeded despite a full ring
  uint64_t nonfinite_samples = 0;  // NaN/Inf guest samples zeroed
  uint64_t clipped_samples = 0;    // |pre-clip| > 1 (clipping demand)
  uint64_t ring_occupancy = 0;     // stereo frames buffered right now
  float peak = 0.0f;               // max |pre-clip sample| since last read
};

Stats GetStats();

// Non-resetting counters for the pump stats line (GetStats resets the
// peak window, so the pump must not use it): ring overrun vs underrun
// next to the XMA totals separates duplicate-client/slow-device from
// pump-starved in the same log line that names dialogue state.
struct Counters {
  uint64_t submitted_frames = 0;
  uint64_t dropped_frames = 0;
  uint64_t consumed_frames = 0;
  uint64_t underrun_frames = 0;
  uint64_t clipped_samples = 0;
  // work696 audit: credit timeouts were counted but never exposed to
  // the pump stats line, so a device consuming slower than the guest
  // (pump proceeding on timeout, ring dropping newest, guest clock
  // running fast) was indistinguishable from healthy pacing there.
  uint64_t credit_timeouts = 0;
  // Non-resetting peak peek (681 audit): the pump stats line can name
  // silent-mixer (submitted advancing, peak 0) vs real PCM without
  // stealing GetStats' reset window from the producer heartbeat.
  float peak = 0.0f;
  // 682 audit: AAudio callbacks with null buffer / non-positive frames,
  // ignored without refreshing consumption (watchdog stays armed).
  uint64_t bad_callbacks = 0;
};
Counters GetCounters();

}  // namespace tw2_audio_output
