// tw2de (2026-12-25, loading stall): TTL cache for flag-file answers.
//
// TW2_FlagFilePresent used to stat() two paths on /storage/emulated/0
// (Android FUSE/MediaProvider) on EVERY call, under a global mutex, and
// the renderer calls it per draw (ComputeViewport key, MakeKey
// force-opaque, ColorWhiteOn), per colour clear, per resolve and per
// present. At menu shape (~30 draws, ~10 clears, ~7 resolves a frame)
// that is on the order of a hundred FUSE stats a frame on the render
// thread; a scene/loading frame with hundreds of draws multiplies it.
// Build 572 made it worse: force-opaque and the AAAA swizzle went from
// static-cached to per-draw/per-bind flag reads for same-APK A/B.
//
// This cache keeps the A/B (a flag file added/removed is seen within
// kTtlMs) while bounding real filesystem probes to one per name per
// second. Pure logic, no platform headers: the device TU
// (tw2_graphics_selftest.cpp) probes with stat(), the host harness
// (F32) probes with a counter and a fake clock.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>

namespace tw2_flag_cache {

class Cache {
 public:
  static constexpr int64_t kTtlMs = 1000;

  // Answer for `name` at `now_ms` (monotonic). `probe` runs only on a
  // miss/expiry; `probes`, when given, counts those runs so the device
  // log can show calls vs real filesystem probes.
  template <typename Probe>
  bool Get(const char *name, int64_t now_ms, Probe &&probe, uint64_t *probes = nullptr) {
    auto it = entries_.find(name);
    if (it != entries_.end() && now_ms < it->second.expires_ms)
      return it->second.present;
    const bool present = probe();
    if (probes)
      ++*probes;
    entries_[name] = Entry{present, now_ms + kTtlMs};
    return present;
  }

  void Clear() { entries_.clear(); }
  size_t size() const { return entries_.size(); }

 private:
  struct Entry {
    bool present = false;
    int64_t expires_ms = 0;
  };
  std::unordered_map<std::string, Entry> entries_;
};

}  // namespace tw2_flag_cache
