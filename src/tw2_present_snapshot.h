// tw2de (2026-12-25, build 572 flicker): present-snapshot bookkeeping.
//
// Build 572 scans the live single-sample direct RT out directly
// (FrontBufferImageImplLocked): the same host texture the guest clears
// and redraws next frame is what the scan-out samples. If that read is
// not strictly ordered before the next frame's clear/draws (barrier
// stage, submission overlap), the display alternates picture /
// cleared-or-partial frames -- the 572 video's black/picture flicker
// at title/menu/loading, with presents never dropping and one stable
// RT identity (44CE2760 slot 27) in the log.
//
// The fix copies the completed RT into our own staging target at Swap
// (the MSAA direct-RT branch already does exactly this) and scans the
// copy out. Two staging buffers alternate, so the scan-out of present
// N and the snapshot copy of present N+1 never touch the same texture
// even if submissions overlap. The guest RT is then only read by the
// copy recorded in the same list, before the scan-out.
//
// This header is the pure logic: which buffer a present uses, and the
// discriminator counters that separate the two remaining families on
// the next device log --
//   * live-exposure: identity stable, writes advance every present,
//     and the snapshot removes the flicker;
//   * guest alternating: identity changes between presents, or the
//     RT's write count does not advance (zero-delta presents: the
//     guest swapped without redrawing the RT, so a black/stale
//     alternate is guest-side and no present copy can invent it).
// The device TU (draw.cpp) feeds it the RT identity/writes at Swap;
// the host harness (F35) tests it exactly.
#pragma once

#include <cstdint>

namespace tw2_present_snapshot {

struct Observation {
  uint32_t buffer = 0;           // staging buffer this present copies into
  bool identity_changed = false; // RT va/generation differs from last present
  uint64_t writes_delta = 0;     // RT writes since the last present (same identity)
  bool zero_delta = false;       // same identity, guest did not redraw the RT
};

class Tracker {
 public:
  // One direct-RT present. Alternates the staging buffer every call,
  // whatever the identity, so consecutive scan-outs never share one.
  Observation Observe(uint32_t guest_va, uint64_t generation, uint64_t writes) {
    Observation obs;
    obs.buffer = next_buffer_;
    next_buffer_ ^= 1u;
    obs.identity_changed = !have_last_ || guest_va != last_va_ || generation != last_generation_;
    if (obs.identity_changed) {
      if (have_last_)
        ++identity_changes_;
    } else {
      obs.writes_delta = writes >= last_writes_ ? writes - last_writes_ : 0;
      obs.zero_delta = obs.writes_delta == 0;
      writes_delta_sum_ += obs.writes_delta;
      if (obs.zero_delta)
        ++zero_delta_presents_;
    }
    have_last_ = true;
    last_va_ = guest_va;
    last_generation_ = generation;
    last_writes_ = writes;
    ++presents_;
    return obs;
  }

  void NoteSnapshotOk() { ++snapshot_ok_; }
  void NoteSnapshotFail() { ++snapshot_fail_; }  // fell back to the live RT
  void NoteLive() { ++live_; }                   // escape flag: live RT by request

  uint64_t presents() const { return presents_; }
  uint64_t snapshot_ok() const { return snapshot_ok_; }
  uint64_t snapshot_fail() const { return snapshot_fail_; }
  uint64_t live() const { return live_; }
  uint64_t identity_changes() const { return identity_changes_; }
  uint64_t zero_delta_presents() const { return zero_delta_presents_; }
  uint64_t writes_delta_sum() const { return writes_delta_sum_; }
  uint32_t last_va() const { return last_va_; }
  uint64_t last_writes() const { return last_writes_; }

 private:
  uint32_t next_buffer_ = 0;
  bool have_last_ = false;
  uint32_t last_va_ = 0;
  uint64_t last_generation_ = 0;
  uint64_t last_writes_ = 0;
  uint64_t presents_ = 0;
  uint64_t snapshot_ok_ = 0;
  uint64_t snapshot_fail_ = 0;
  uint64_t live_ = 0;
  uint64_t identity_changes_ = 0;
  uint64_t zero_delta_presents_ = 0;
  uint64_t writes_delta_sum_ = 0;
};

}  // namespace tw2_present_snapshot
