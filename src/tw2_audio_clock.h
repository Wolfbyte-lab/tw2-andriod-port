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
// calls the guest mixer at 60 Hz, samples dropped, silent. The historic
// registration hang was thread creation inside the guest's registration
// call; the pump thread is now created from the vblank host thread
// (Tw2AudioMaybeStartPump), and RegisterClient itself only stores the
// callback and sets an atomic. Escape hatch restoring the old refusal:
// tw2-audio-no-virtual.txt / TW2_AUDIO_NO_VIRTUAL=1.
#pragma once

#include <cstdint>

namespace tw2_audio_clock {

enum class Mode {
  kRefuse,        // old behaviour: registration fails, no clock at all
  kVirtualClock,  // registration succeeds, 60 Hz pump, samples dropped
};

// off/on keep their old meanings for the log line (both are silent here);
// only the explicit no-virtual opt-out refuses registration.
inline Mode DecideMode(bool /*off_requested*/, bool /*on_requested*/,
                       bool no_virtual_requested) {
  return no_virtual_requested ? Mode::kRefuse : Mode::kVirtualClock;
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
};

struct StallInput {
  uint64_t since_entry_pictures = 0;  // pictures decoded for this player
  int64_t entry_age_ms = 0;           // time in status 5
  int64_t no_progress_ms = 0;         // time since last decoded picture
  int64_t sfv_age_ms = -1;            // time since last '@SFV' chunk (-1: none)
  int written_stage = 0;              // 0 none, 1 stage1 done, 2 done
  bool stage1_wrote = false;          // stage 1 actually wrote a word
  int64_t stage_age_ms = 0;           // time since stage 1
};

inline StallAction DecideStall(const StallInput& in) {
  if (in.written_stage >= 2)
    return StallAction::kNone;
  if (in.written_stage == 1) {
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

}  // namespace tw2_audio_clock
