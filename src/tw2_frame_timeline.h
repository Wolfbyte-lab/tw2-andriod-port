// work1001 frame timeline census (log-only, held offline; design work997).
//
// One per-swap record joining the three legs that have never shared a
// clock or a frame id: guest production (device.cpp Swap hook), render
// record (render_thread.cpp QueueFrame boundary) and plume waits/GPU
// (plume_vulkan.cpp submit/acquire/present/fence + per-command-list
// VkQueryPool timestamps read late). No behaviour change: nothing here
// feeds a decision, a hold, or a present mode. Default ON in a build
// that already earns device data; escape tw2-no-frame-timeline.txt
// (register in tw2_graphics_selftest.cpp kFlags + MainActivity Reset
// when folded; never hand the escape to Yousef as a test flag).
//
// Clocks: wall = CLOCK_MONOTONIC, cpu = CLOCK_THREAD_CPUTIME_ID read
// on the thread being measured. wall-cpu over a span is time that
// thread was blocked or descheduled; cpu alone is work it actually
// did. That split is the point: record_cpu high = record work,
// busy-wall minus record_cpu high = contention inside active items,
// guest production wall high with cpu low = guest blocked on
// vblank/fence, not simulating.
//
// Attribution honesty: guest/record fields are exact by swap ordinal.
// Plume spans are attributed to the frame current on the calling
// thread (set at the QueueFrame closure), so a scene submit recorded
// during draw items lands on the previous swap: +-1 frame, exact in
// window aggregate. GPU durations are attributed to the frame current
// at executeCommandLists and read late (next begin() of the same
// list, after its fence), so they arrive a few frames after the
// record they join; gpu_lists coverage in the dump says how many of
// the window's frames actually got a GPU sum. video.cpp is not in
// this overlay tree, so the GPU leg is per command list in plume,
// independent of Video::LastGpuWallMs -- which is logged beside it
// (gpu_field) as the sanity gate: >20% median divergence retires the
// old GPU field as evidence (work997, DRS caveat).
//
// Dump: one [frame-timeline] block per 300 heavy swaps, percentiles
// p50/p90/p99/max over exactly those 300, plus queue_wait~prev_busy
// correlation over ALL of them (no drop-only selection: the work960
// caveat). hits= is the work997 pre-committed threshold bitmask:
// 1 record-cpu, 2 gpu>=33, 4 queueing, 8 wait, 16 guest-pacing,
// 32 contention. A hit names the next lever; it is not a fix claim.
//
// work1016 extension (work1015b design, log-only, same escape, no new
// flag): driver identity once (VkPhysicalDeviceDriverProperties via
// plume), binary-vs-timeline semaphore counters per window, and a
// read-only KGSL gpuclk/max_gpuclk/gpubusy sysfs sample per window.
// Grep of the assembled stack1015 overlay found ZERO timeline
// semaphore use: no VkTimelineSemaphoreSubmitInfo, no
// vkWaitSemaphores/vkGetSemaphoreCounterValue/vkSignalSemaphore, no
// VK_SEMAPHORE_TYPE_TIMELINE; the sole vkCreateSemaphore (plume
// VulkanCommandSemaphore) passes pNext=nullptr, i.e. binary. So the
// tl_* counters have no call sites in this overlay and are expected
// zero; the binary create/submit counters in the same line prove the
// census is live, and zero tl_* over gameplay windows kills the
// Turnip/KGSL emulated-timeline submit-wait lead for this code path
// (absent TUs video.cpp/present.cpp/rex SDK are not counted -- the
// residual caveat). Submit span itself is already priced above
// (submit/submit_cpu); no duplicate span added. gpuclk kill gates
// (work1015b): >=90% of max in >=3 gameplay windows = governor dead;
// <=70% while gpu p50 >=25ms = clock-floor A/B justified (own run).
// Sysfs denied/unreadable is logged once and never retried or spammed;
// nothing is ever written to sysfs.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <iterator>  // work1012b: std::begin/end were transitive only
#include <mutex>
#include <utility>  // std::move (work1011d: was transitive only)
#include <vector>

#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
#include <ctime>
#define TW2_TL_HAVE_CPU_CLOCK 1
#else
#define TW2_TL_HAVE_CPU_CLOCK 0
#endif

extern "C" void TW2_PortLog(const char *msg);
extern "C" bool TW2_FlagFilePresent(const char *name) __attribute__((weak));
#if defined(__linux__) || defined(__ANDROID__)
#include <sys/resource.h>
#define TW2_TL_HAVE_RUSAGE 1
#else
#define TW2_TL_HAVE_RUSAGE 0
#endif
extern "C" void TW2_LogStats(uint64_t *, uint64_t *, double *)
    __attribute__((weak));
extern "C" void TW2_FlagFileStats(uint64_t *, uint64_t *)
    __attribute__((weak));
extern "C" double TW2_FlagFileTimeMs() __attribute__((weak));

namespace tw2_timeline {

inline bool On() {
  static const bool on =
      !TW2_FlagFilePresent || !TW2_FlagFilePresent("tw2-no-frame-timeline.txt");
  return on;
}
inline bool CpuClockValid() { return TW2_TL_HAVE_CPU_CLOCK != 0; }

inline uint64_t NowWallNs() {
#if TW2_TL_HAVE_CPU_CLOCK
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
#endif
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}
// CPU consumed by the calling thread. Only meaningful read on the
// thread whose span it brackets; falls back to wall where the clock
// does not exist (cpu_valid=0 in the banner, cpu fields then equal
// wall and must not be judged).
inline uint64_t NowCpuNs() {
#if TW2_TL_HAVE_CPU_CLOCK
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
#endif
  return NowWallNs();
}
inline double Ms(uint64_t later, uint64_t earlier) {
  return later >= earlier ? double(later - earlier) / 1.0e6 : 0.0;
}

enum class Span : int { kSubmit = 0, kAcquire = 1, kPresentCall = 2, kFence = 3 };

struct Record {
  uint64_t id = 0;
  bool heavy = false;
  bool complete = false;  // render boundary seen
  uint64_t draws = 0;
  uint64_t swap_entry_wall = 0;
  double guest_prod_ms = -1;   // prev Swap exit -> this entry (wall)
  double guest_cpu_ms = -1;    // guest thread CPU over the same span
  double swap_period_ms = -1;  // entry -> entry
  double qframe_wait_ms = -1;  // guest blocked in QueueFrame (+pacing)
  int64_t queue_depth = -1;    // queued-done at QueueFrame entry
  int64_t vblank_delta = -1;
  double queue_wait_ms = -1;   // swap entry -> render boundary
  double between_wall_ms = -1; // prev closure end -> this boundary
  double record_cpu_ms = -1;   // render CPU over that interval
  double busy_ms = -1;         // existing g_busy-waited accounting
  double waited_scope_ms = -1; // WaitScope total since last frame
  double prev_busy_ms = -1;
  double present_item_wall_ms = -1; // QueueFrame closure (incl bookkeeping)
  double present_item_cpu_ms = -1;
  double submit_ms = 0, submit_cpu_ms = 0;
  double acquire_ms = 0, present_call_ms = 0, fence_ms = 0;
  uint32_t submit_count = 0, acquire_count = 0, present_count = 0, fence_count = 0;
  double gpu_ms = 0;        // late-attributed command-list GPU sum
  uint32_t gpu_lists = 0;
  double gpu_field_ms = -1; // Video::LastGpuWallMs at this present
};

struct State {
  std::mutex mutex;
  Record ring[1024]{};
  std::atomic<uint64_t> guest_id{0};
  // Guest thread stamps (written under mutex by the one Swap caller).
  uint64_t prev_entry_wall = 0, prev_exit_wall = 0, prev_exit_cpu = 0;
  // Render thread stamps.
  uint64_t prev_closure_end_wall = 0, prev_closure_end_cpu = 0;
  uint64_t boundary_wall = 0, boundary_cpu = 0;
  double prev_busy_ms = -1;
  uint64_t heavy_complete = 0;
  uint64_t windows = 0;
  std::atomic<uint64_t> stamps{0}, span_calls{0};
  std::atomic<uint64_t> gpu_not_ready{0}, gpu_dropped{0}, gpu_no_valid_bits{0};
  std::atomic<uint64_t> stall_lines{0};
  // work1016 semaphore census (cumulative; DumpWindow prints deltas).
  std::atomic<uint64_t> sem_create_binary{0}, sem_create_timeline{0};
  std::atomic<uint64_t> submit_wait_sem{0}, submit_signal_sem{0};
  std::atomic<uint64_t> tl_wait_calls{0}, tl_poll_calls{0}, tl_signal_calls{0};
  // Previous-window counter values; touched only by DumpWindow.
  uint64_t prev_sem_bin = 0, prev_sem_tl = 0, prev_sub_wait = 0;
  uint64_t prev_sub_signal = 0, prev_tl_wait = 0, prev_tl_poll = 0;
  uint64_t prev_tl_signal = 0;
  std::atomic<bool> driver_said{false};
  std::atomic<bool> sysfs_denied_said{false};
  std::atomic<bool> gpuclk_dead{false}, gpuclk_max_dead{false};
  std::atomic<bool> gpubusy_dead{false};
  bool banner_said = false;
  // work1017a seams previous-window sample (DumpWindow only).
  bool seams_valid = false;
  long prev_r_minflt = 0, prev_r_majflt = 0, prev_r_nvcsw = 0,
       prev_r_nivcsw = 0, prev_p_minflt = 0, prev_p_majflt = 0,
       prev_p_nivcsw = 0;
  double prev_r_utime_ms = 0, prev_r_stime_ms = 0;
  uint64_t prev_log_calls = 0, prev_log_bytes = 0, prev_flag_calls = 0,
           prev_flag_probes = 0;
  double prev_log_ms = 0, prev_flag_ms = 0;
};
inline State &S() {
  static State state;
  return state;
}
inline thread_local uint64_t t_current_id = 0;

inline Record *SlotLocked(uint64_t id, bool create) {
  Record &r = S().ring[id & 1023];
  if (r.id != id) {
    if (!create)
      return nullptr;
    r = Record{};
    r.id = id;
  }
  return &r;
}
inline void BannerLocked() {
  if (S().banner_said)
    return;
  S().banner_said = true;
  char line[256];
  std::snprintf(line, sizeof(line),
                "[frame-timeline] engaged (log-only; escape "
                "tw2-no-frame-timeline.txt) cpu_clock=%s window=300heavy "
                "hits:1recordcpu 2gpu33 4queueing 8wait 16guest 32contention",
                CpuClockValid() ? "thread_cputime" : "INVALID-wall-fallback");
  TW2_PortLog(line);
}

// ---- guest leg (device.cpp, Swap caller thread) ----
inline void OnSwapEntry(uint64_t id, bool heavy, uint64_t draws, int64_t vblank_delta) {
  if (!On() || id == 0)
    return;
  const uint64_t wall = NowWallNs(), cpu = NowCpuNs();
  S().stamps.fetch_add(2, std::memory_order_relaxed);
  S().guest_id.store(id, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(S().mutex);
  BannerLocked();
  Record *r = SlotLocked(id, true);
  r->heavy = heavy;
  r->draws = draws;
  r->vblank_delta = vblank_delta;
  r->swap_entry_wall = wall;
  if (S().prev_entry_wall)
    r->swap_period_ms = Ms(wall, S().prev_entry_wall);
  if (S().prev_exit_wall) {
    r->guest_prod_ms = Ms(wall, S().prev_exit_wall);
    r->guest_cpu_ms = Ms(cpu, S().prev_exit_cpu);
  }
  S().prev_entry_wall = wall;
}
inline void OnSwapExit(uint64_t id, double qframe_wait_ms) {
  if (!On() || id == 0)
    return;
  const uint64_t wall = NowWallNs(), cpu = NowCpuNs();
  S().stamps.fetch_add(2, std::memory_order_relaxed);
  bool stall = qframe_wait_ms > 100.0;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    if (Record *r = SlotLocked(id, false))
      r->qframe_wait_ms = qframe_wait_ms;
    S().prev_exit_wall = wall;
    S().prev_exit_cpu = cpu;
  }
  if (stall && S().stall_lines.fetch_add(1, std::memory_order_relaxed) < 16) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "[frame-timeline] stall swap=%llu qframe_wait=%.1fms",
                  (unsigned long long)id, qframe_wait_ms);
    TW2_PortLog(line);
  }
}
inline void OnQueueDepth(uint64_t id, int64_t depth) {
  if (!On() || id == 0)
    return;
  std::lock_guard<std::mutex> lock(S().mutex);
  if (Record *r = SlotLocked(id, false))
    r->queue_depth = depth;
}

// ---- plume leg (any thread; attribution +-1 frame, see header) ----
inline uint64_t CurrentId() {
  return t_current_id ? t_current_id : S().guest_id.load(std::memory_order_relaxed);
}
inline void AddSpan(Span kind, uint64_t wall_ns, uint64_t cpu_ns) {
  if (!On())
    return;
  const uint64_t id = CurrentId();
  if (id == 0)
    return;
  S().span_calls.fetch_add(1, std::memory_order_relaxed);
  const double ms = double(wall_ns) / 1.0e6;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    Record *r = SlotLocked(id, false);
    if (!r)
      return;
    switch (kind) {
    case Span::kSubmit:
      r->submit_ms += ms;
      r->submit_cpu_ms += double(cpu_ns) / 1.0e6;
      ++r->submit_count;
      break;
    case Span::kAcquire:
      r->acquire_ms += ms;
      ++r->acquire_count;
      break;
    case Span::kPresentCall:
      r->present_call_ms += ms;
      ++r->present_count;
      break;
    case Span::kFence:
      r->fence_ms += ms;
      ++r->fence_count;
      break;
    }
  }
  if (kind == Span::kFence && ms > 100.0 &&
      S().stall_lines.fetch_add(1, std::memory_order_relaxed) < 16) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "[frame-timeline] stall swap~%llu fence_wait=%.1fms",
                  (unsigned long long)id, ms);
    TW2_PortLog(line);
  }
}
inline void OnGpuMs(uint64_t id, double gpu_ms) {
  if (!On() || id == 0 || gpu_ms < 0)
    return;
  std::lock_guard<std::mutex> lock(S().mutex);
  Record *r = SlotLocked(id, false);
  if (!r) {
    S().gpu_dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  r->gpu_ms += gpu_ms;
  ++r->gpu_lists;
}
inline void OnGpuSkip(bool not_ready) {
  if (not_ready)
    S().gpu_not_ready.fetch_add(1, std::memory_order_relaxed);
  else
    S().gpu_dropped.fetch_add(1, std::memory_order_relaxed);
}
inline void OnGpuNoValidBits() {
  S().gpu_no_valid_bits.fetch_add(1, std::memory_order_relaxed);
}
inline void OnGpuField(uint64_t id, double field_ms) {
  if (!On() || id == 0)
    return;
  std::lock_guard<std::mutex> lock(S().mutex);
  if (Record *r = SlotLocked(id, false))
    r->gpu_field_ms = field_ms;
}

// ---- work1016 semaphore / driver / gpuclk census (log-only) ----
// Counters only; nothing here feeds a decision. The tl_* hooks have
// no call sites in the overlay today (see header grep note): they
// exist so any future timeline use is counted at its introduction,
// and so the window line can print the zeros beside live binary
// traffic instead of omitting the lead.
inline void OnSemaphoreCreate(bool timeline) {
  if (!On())
    return;
  (timeline ? S().sem_create_timeline : S().sem_create_binary)
      .fetch_add(1, std::memory_order_relaxed);
}
inline void OnSubmitSemaphores(uint32_t wait_count, uint32_t signal_count) {
  if (!On())
    return;
  S().submit_wait_sem.fetch_add(wait_count, std::memory_order_relaxed);
  S().submit_signal_sem.fetch_add(signal_count, std::memory_order_relaxed);
}
inline void OnTimelineWait() {
  if (On())
    S().tl_wait_calls.fetch_add(1, std::memory_order_relaxed);
}
inline void OnTimelinePoll() {
  if (On())
    S().tl_poll_calls.fetch_add(1, std::memory_order_relaxed);
}
inline void OnTimelineSignal() {
  if (On())
    S().tl_signal_calls.fetch_add(1, std::memory_order_relaxed);
}
// Driver identity, logged once. Strings are driver-supplied: copy
// bounded, flatten newlines, never trust termination beyond cap.
// driver_info on Turnip carries the Mesa version string, which is
// what prices the pre/post e984ef29 timeline-emulation class.
inline void OnDriverIdentity(uint32_t driver_id, const char *driver_name,
                             const char *driver_info, uint32_t api_version,
                             uint32_t driver_version) {
  if (!On() || S().driver_said.exchange(true, std::memory_order_relaxed))
    return;
  char name[128], info[192];
  auto clean = [](char *dst, size_t cap, const char *src) {
    size_t i = 0;
    if (src)
      for (; i + 1 < cap && src[i]; ++i)
        dst[i] = (src[i] == '\n' || src[i] == '\r') ? ' ' : src[i];
    dst[i] = '\0';
  };
  clean(name, sizeof(name), driver_name);
  clean(info, sizeof(info), driver_info);
  char line[512];
  std::snprintf(line, sizeof(line),
                "[frame-timeline] driver id=%u name=\"%s\" info=\"%s\" "
                "api=0x%08x driver_version=0x%08x",
                driver_id, name, info, api_version, driver_version);
  TW2_PortLog(line);
}
struct GpuClockSample {
  long long clk = -1, max_clk = -1, busy = -1, busy_total = -1;
};
// Read-only sysfs sample, once per window. A failed open/parse
// latches that file dead (no retry) and logs denied once total:
// SELinux denial on KGSL nodes is expected on some builds and must
// not spam or perturb the frame path. Never writes sysfs.
inline bool ReadSysfsPair(const char *path, std::atomic<bool> &dead,
                          long long &first, long long &second) {
  if (dead.load(std::memory_order_relaxed))
    return false;
  std::FILE *f = std::fopen(path, "r");
  char text[128] = {};
  const bool ok = f && std::fgets(text, sizeof(text), f);
  const int err = errno;
  if (f)
    std::fclose(f);
  char *end = nullptr;
  const long long a = ok ? std::strtoll(text, &end, 10) : -1;
  if (!ok || end == text) {
    dead.store(true, std::memory_order_relaxed);
    if (!S().sysfs_denied_said.exchange(true, std::memory_order_relaxed)) {
      char line[256];
      std::snprintf(line, sizeof(line),
                    "[frame-timeline] gpuclk sysfs unreadable (%s errno=%d); "
                    "governor leg blind for denied nodes, not retried",
                    path, err);
      TW2_PortLog(line);
    }
    return false;
  }
  first = a;
  char *end2 = nullptr;
  const long long b = std::strtoll(end, &end2, 10);
  second = (end2 != end) ? b : -1;
  return true;
}
inline GpuClockSample SampleGpuClock() {
  GpuClockSample s;
  long long spare = -1;
  ReadSysfsPair("/sys/class/kgsl/kgsl-3d0/gpuclk", S().gpuclk_dead, s.clk,
                spare);
  ReadSysfsPair("/sys/class/kgsl/kgsl-3d0/max_gpuclk", S().gpuclk_max_dead,
                s.max_clk, spare);
  ReadSysfsPair("/sys/class/kgsl/kgsl-3d0/gpubusy", S().gpubusy_dead, s.busy,
                s.busy_total);
  return s;
}

// ---- aggregation ----
struct Pct {
  double p50 = -1, p90 = -1, p99 = -1, max = -1;
  size_t n = 0;
};
inline Pct Percentiles(std::vector<double> xs) {
  Pct out;
  xs.erase(std::remove_if(xs.begin(), xs.end(), [](double x) { return x < 0; }),
           xs.end());
  out.n = xs.size();
  if (xs.empty())
    return out;
  std::sort(xs.begin(), xs.end());
  auto q = [&](double f) { return xs[size_t(f * double(xs.size() - 1) + 0.5)]; };
  out.p50 = q(0.5);
  out.p90 = q(0.9);
  out.p99 = q(0.99);
  out.max = xs.back();
  return out;
}
inline void FmtPct(char *buf, size_t cap, const char *name, const Pct &p) {
  std::snprintf(buf, cap, " %s=%.1f/%.1f/%.1f/%.1f", name, p.p50, p.p90, p.p99,
                p.max);
}

inline void DumpWindow(std::vector<Record> recs) {
  // Exactly the last 300 heavy complete records, oldest first.
  std::sort(recs.begin(), recs.end(),
            [](const Record &a, const Record &b) { return a.id < b.id; });
  std::vector<Record> heavy;
  for (const Record &r : recs)
    if (r.heavy && r.complete)
      heavy.push_back(r);
  if (heavy.size() > 300)
    heavy.erase(heavy.begin(), heavy.end() - 300);
  if (heavy.size() < 300)
    return;
  auto col = [&](double Record::*f) {
    std::vector<double> xs;
    xs.reserve(heavy.size());
    for (const Record &r : heavy)
      xs.push_back(r.*f);
    return Percentiles(std::move(xs));
  };
  auto derived = [&](auto fn) {
    std::vector<double> xs;
    xs.reserve(heavy.size());
    for (const Record &r : heavy)
      xs.push_back(fn(r));
    return Percentiles(std::move(xs));
  };
  const Pct guest_prod = col(&Record::guest_prod_ms);
  const Pct guest_cpu = col(&Record::guest_cpu_ms);
  const Pct swap_period = col(&Record::swap_period_ms);
  const Pct qframe = col(&Record::qframe_wait_ms);
  const Pct queue_wait = col(&Record::queue_wait_ms);
  const Pct between = col(&Record::between_wall_ms);
  const Pct record_cpu = col(&Record::record_cpu_ms);
  const Pct busy = col(&Record::busy_ms);
  const Pct waited = col(&Record::waited_scope_ms);
  const Pct contention = derived([](const Record &r) {
    return (r.busy_ms >= 0 && r.record_cpu_ms >= 0)
               ? std::max(0.0, r.busy_ms - r.record_cpu_ms)
               : -1.0;
  });
  const Pct present_item = col(&Record::present_item_wall_ms);
  const Pct submit = col(&Record::submit_ms);
  const Pct submit_cpu = col(&Record::submit_cpu_ms);
  const Pct acquire = col(&Record::acquire_ms);
  const Pct present_call = col(&Record::present_call_ms);
  const Pct fence = col(&Record::fence_ms);
  const Pct gpu = derived(
      [](const Record &r) { return r.gpu_lists ? r.gpu_ms : -1.0; });
  const Pct gpu_field = col(&Record::gpu_field_ms);
  const Pct draws = derived([](const Record &r) { return double(r.draws); });
  const Pct vblank = derived(
      [](const Record &r) { return r.vblank_delta >= 0 ? double(r.vblank_delta) : -1.0; });
  // queue_wait ~ prev_busy over all 300 (work960 selection-bias test).
  double mx = 0, my = 0, sxx = 0, sxy = 0, syy = 0;
  size_t cn = 0;
  for (const Record &r : heavy)
    if (r.queue_wait_ms >= 0 && r.prev_busy_ms >= 0) {
      mx += r.prev_busy_ms;
      my += r.queue_wait_ms;
      ++cn;
    }
  double corr = 0, slope = 0;
  if (cn > 2) {
    mx /= double(cn);
    my /= double(cn);
    for (const Record &r : heavy)
      if (r.queue_wait_ms >= 0 && r.prev_busy_ms >= 0) {
        const double dx = r.prev_busy_ms - mx, dy = r.queue_wait_ms - my;
        sxx += dx * dx;
        sxy += dx * dy;
        syy += dy * dy;
      }
    if (sxx > 0 && syy > 0) {
      slope = sxy / sxx;
      corr = sxy / std::sqrt(sxx * syy);
    }
  }
  size_t gpu_covered = 0;
  uint64_t gpu_lists = 0, submits = 0;
  for (const Record &r : heavy) {
    if (r.gpu_lists)
      ++gpu_covered;
    gpu_lists += r.gpu_lists;
    submits += r.submit_count;
  }
  auto frac_over = [&](double Record::*f, double edge) {
    size_t over = 0;
    for (const Record &r : heavy)
      if (r.*f > edge)
        ++over;
    return double(over) / double(heavy.size());
  };
  // work997 pre-committed hits (see header). GPU hits require coverage.
  const bool gpu_ok = gpu_covered * 2 >= heavy.size();
  int hits = 0;
  if (record_cpu.p50 >= 16.0 && gpu_ok && gpu.p50 <= 20.0)
    hits |= 1;
  if (gpu_ok && gpu.p50 >= 33.0 && record_cpu.p50 >= 0 && record_cpu.p50 < 12.0)
    hits |= 2;
  if (queue_wait.p50 >= 12.0 && record_cpu.p50 >= 0 && gpu_ok &&
      record_cpu.p50 + gpu.p50 <= 25.0 && slope >= 0.6 && slope <= 0.9 &&
      corr >= 0.8)
    hits |= 4;
  if (acquire.p50 >= 8.0 || present_call.p50 >= 8.0 || fence.p50 >= 8.0 ||
      acquire.p90 >= 16.7 || present_call.p90 >= 16.7 || fence.p90 >= 16.7)
    hits |= 8;
  const double host_sum = record_cpu.p50 + submit.p50 + acquire.p50 +
                          present_call.p50 + fence.p50;
  if (host_sum <= 25.0 && swap_period.p50 >= 40.0)
    hits |= 16;
  if (contention.p50 >= 8.0)
    hits |= 32;
  const double gpu_diverge =
      (gpu_ok && gpu_field.p50 > 0)
          ? std::abs(gpu.p50 - gpu_field.p50) / gpu_field.p50
          : -1.0;

  char buf[1024];
  char seg[128];
  size_t used = size_t(std::snprintf(
      buf, sizeof(buf),
      "[frame-timeline] win swaps %llu-%llu heavy=300 hits=%d draws=%.0f "
      "vblank_delta=%.1f",
      (unsigned long long)heavy.front().id, (unsigned long long)heavy.back().id,
      hits, draws.p50, vblank.p50));
  auto add = [&](const char *name, const Pct &p) {
    if (used + 64 >= sizeof(buf))
      return;
    FmtPct(seg, sizeof(seg), name, p);
    used += size_t(std::snprintf(buf + used, sizeof(buf) - used, "%s", seg));
  };
  add("guest_prod", guest_prod);
  add("guest_cpu", guest_cpu);
  add("swap_period", swap_period);
  add("qframe_wait", qframe);
  add("queue_wait", queue_wait);
  TW2_PortLog(buf);
  used = size_t(std::snprintf(buf, sizeof(buf), "[frame-timeline] record"));
  add("between_wall", between);
  add("record_cpu", record_cpu);
  add("busy", busy);
  add("waited_scope", waited);
  add("contention", contention);
  add("present_item", present_item);
  TW2_PortLog(buf);
  used = size_t(std::snprintf(
      buf, sizeof(buf),
      "[frame-timeline] waits/gpu submits_per=%.1f gpu_cov=%zu/300 "
      "gpu_lists_per=%.1f gpu_not_ready=%llu gpu_dropped=%llu "
      "no_valid_bits=%llu gpu_diverge=%.2f corr_queue_prevbusy=%.2f "
      "slope=%.2f over33:qframe=%.2f,queue=%.2f,fence=%.2f stamps=%llu "
      "spans=%llu",
      double(submits) / double(heavy.size()), gpu_covered,
      double(gpu_lists) / double(heavy.size()),
      (unsigned long long)S().gpu_not_ready.load(std::memory_order_relaxed),
      (unsigned long long)S().gpu_dropped.load(std::memory_order_relaxed),
      (unsigned long long)S().gpu_no_valid_bits.load(std::memory_order_relaxed),
      gpu_diverge, corr, slope, frac_over(&Record::qframe_wait_ms, 33.0),
      frac_over(&Record::queue_wait_ms, 33.0),
      frac_over(&Record::fence_ms, 33.0),
      (unsigned long long)S().stamps.load(std::memory_order_relaxed),
      (unsigned long long)S().span_calls.load(std::memory_order_relaxed)));
  add("submit", submit);
  add("submit_cpu", submit_cpu);
  add("acquire", acquire);
  add("present_call", present_call);
  add("fence", fence);
  add("gpu", gpu);
  add("gpu_field", gpu_field);
  TW2_PortLog(buf);
  // work1016: per-window semaphore deltas + gpuclk sample. Binary
  // traffic nonzero with tl_* zero = timeline lead dead in overlay.
  {
    auto delta = [](std::atomic<uint64_t> &counter, uint64_t &prev) {
      const uint64_t now = counter.load(std::memory_order_relaxed);
      const uint64_t d = now - prev;
      prev = now;
      return d;
    };
    const GpuClockSample clk = SampleGpuClock();
    const double clk_pct =
        (clk.clk >= 0 && clk.max_clk > 0)
            ? 100.0 * double(clk.clk) / double(clk.max_clk)
            : -1.0;
    char line[384];
    std::snprintf(
        line, sizeof(line),
        "[frame-timeline] sem/gpuclk sem_create_bin=%llu sem_create_tl=%llu "
        "submit_wait_sem=%llu submit_signal_sem=%llu tl_wait=%llu "
        "tl_poll=%llu tl_signal=%llu gpuclk=%lld gpuclk_max=%lld "
        "gpuclk_pct=%.0f gpubusy=%lld/%lld",
        (unsigned long long)delta(S().sem_create_binary, S().prev_sem_bin),
        (unsigned long long)delta(S().sem_create_timeline, S().prev_sem_tl),
        (unsigned long long)delta(S().submit_wait_sem, S().prev_sub_wait),
        (unsigned long long)delta(S().submit_signal_sem, S().prev_sub_signal),
        (unsigned long long)delta(S().tl_wait_calls, S().prev_tl_wait),
        (unsigned long long)delta(S().tl_poll_calls, S().prev_tl_poll),
        (unsigned long long)delta(S().tl_signal_calls, S().prev_tl_signal),
        clk.clk, clk.max_clk, clk_pct, clk.busy, clk.busy_total);
    TW2_PortLog(line);
  }
  // work1017a seams: kernel/fault/deschedule/log/flag price per
  // heavy frame. DumpWindow runs on the render thread
  // (OnRenderBoundary), so RUSAGE_THREAD is the render thread.
  // First window stores the baseline and prints baseline=1:
  // boot-to-now totals must never be divided by 300.
  {
    const double frames = double(heavy.size());
    long r_minflt = -1, r_majflt = -1, r_nvcsw = -1, r_nivcsw = -1;
    long p_minflt = -1, p_majflt = -1, p_nivcsw = -1;
    double r_utime = -1, r_stime = -1;
#if TW2_TL_HAVE_RUSAGE
    rusage ru{};
    if (::getrusage(RUSAGE_THREAD, &ru) == 0) {
      r_minflt = ru.ru_minflt; r_majflt = ru.ru_majflt;
      r_nvcsw = ru.ru_nvcsw; r_nivcsw = ru.ru_nivcsw;
      r_utime = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3;
      r_stime = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
    }
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
      p_minflt = ru.ru_minflt; p_majflt = ru.ru_majflt;
      p_nivcsw = ru.ru_nivcsw;
    }
#endif
    uint64_t log_calls = 0, log_bytes = 0, flag_calls = 0,
             flag_probes = 0;
    double log_ms = 0, flag_ms = 0;
    if (TW2_LogStats) TW2_LogStats(&log_calls, &log_bytes, &log_ms);
    if (TW2_FlagFileStats) TW2_FlagFileStats(&flag_calls, &flag_probes);
    if (TW2_FlagFileTimeMs) flag_ms = TW2_FlagFileTimeMs();
    State &st = S();
    const bool base = !st.seams_valid;
    auto dfr = [&](double now, double prev) {
      return base ? -1.0 : (now - prev) / frames;
    };
    const double stime_fr = dfr(r_stime, st.prev_r_stime_ms);
    const double minflt_fr = dfr(double(r_minflt), double(st.prev_r_minflt));
    const double nivcsw_fr = dfr(double(r_nivcsw), double(st.prev_r_nivcsw));
    const double log_ms_fr = dfr(log_ms, st.prev_log_ms);
    const double flag_ms_fr = dfr(flag_ms, st.prev_flag_ms);
    const long majflt_d = base ? -1 : r_majflt - st.prev_r_majflt;
    int hits_seams = 0;
    if (!base) {
      if (stime_fr >= 3.0) hits_seams |= 1;
      if (minflt_fr >= 500.0) hits_seams |= 2;
      if (majflt_d > 0) hits_seams |= 4;
      if (nivcsw_fr >= 10.0) hits_seams |= 8;
      if (log_ms_fr >= 1.0) hits_seams |= 16;
      if (flag_ms_fr >= 1.0) hits_seams |= 32;
    }
    char line[512];
    std::snprintf(
        line, sizeof(line),
        "[frame-timeline] seams baseline=%d hits_seams=%d "
        "render_minflt/fr=%.1f render_majflt=%ld render_nvcsw/fr=%.1f "
        "render_nivcsw/fr=%.1f render_utime_ms/fr=%.2f "
        "render_stime_ms/fr=%.2f proc_minflt/fr=%.1f proc_majflt=%ld "
        "proc_nivcsw/fr=%.1f log_calls/fr=%.1f log_bytes/fr=%.0f "
        "log_ms/fr=%.3f flag_calls/fr=%.1f flag_probes/fr=%.2f "
        "flag_ms/fr=%.3f",
        base ? 1 : 0, hits_seams, minflt_fr, majflt_d,
        dfr(double(r_nvcsw), double(st.prev_r_nvcsw)), nivcsw_fr,
        dfr(r_utime, st.prev_r_utime_ms), stime_fr,
        dfr(double(p_minflt), double(st.prev_p_minflt)),
        base ? -1L : p_majflt - st.prev_p_majflt,
        dfr(double(p_nivcsw), double(st.prev_p_nivcsw)),
        dfr(double(log_calls), double(st.prev_log_calls)),
        dfr(double(log_bytes), double(st.prev_log_bytes)), log_ms_fr,
        dfr(double(flag_calls), double(st.prev_flag_calls)),
        dfr(double(flag_probes), double(st.prev_flag_probes)),
        flag_ms_fr);
    TW2_PortLog(line);
    st.seams_valid = true;
    st.prev_r_minflt = r_minflt; st.prev_r_majflt = r_majflt;
    st.prev_r_nvcsw = r_nvcsw; st.prev_r_nivcsw = r_nivcsw;
    st.prev_p_minflt = p_minflt; st.prev_p_majflt = p_majflt;
    st.prev_p_nivcsw = p_nivcsw;
    st.prev_r_utime_ms = r_utime; st.prev_r_stime_ms = r_stime;
    st.prev_log_calls = log_calls; st.prev_log_bytes = log_bytes;
    st.prev_flag_calls = flag_calls; st.prev_flag_probes = flag_probes;
    st.prev_log_ms = log_ms; st.prev_flag_ms = flag_ms;
  }
}

// ---- render leg (render_thread.cpp, render thread) ----
// Boundary: the QueueFrame closure for `id` is about to run; every
// draw item for this frame has already run on this thread.
inline void OnRenderBoundary(uint64_t id, bool heavy, double busy_ms,
                             double waited_ms) {
  if (!On() || id == 0)
    return;
  const uint64_t wall = NowWallNs(), cpu = NowCpuNs();
  S().stamps.fetch_add(2, std::memory_order_relaxed);
  t_current_id = id;
  std::vector<Record> dump;
  {
    std::lock_guard<std::mutex> lock(S().mutex);
    BannerLocked();
    Record *r = SlotLocked(id, true);
    r->heavy = heavy;
    r->complete = true;
    if (r->swap_entry_wall)
      r->queue_wait_ms = Ms(wall, r->swap_entry_wall);
    if (S().prev_closure_end_wall) {
      r->between_wall_ms = Ms(wall, S().prev_closure_end_wall);
      r->record_cpu_ms = Ms(cpu, S().prev_closure_end_cpu);
    }
    r->busy_ms = busy_ms;
    r->waited_scope_ms = waited_ms;
    r->prev_busy_ms = S().prev_busy_ms;
    S().prev_busy_ms = busy_ms;
    S().boundary_wall = wall;
    S().boundary_cpu = cpu;
    if (heavy && ++S().heavy_complete % 300 == 0 && S().windows < 60) {
      ++S().windows;
      dump.assign(std::begin(S().ring), std::end(S().ring));
    }
  }
  if (!dump.empty())
    DumpWindow(std::move(dump));
}
inline void OnPresentItemEnd(uint64_t id) {
  if (!On() || id == 0)
    return;
  const uint64_t wall = NowWallNs(), cpu = NowCpuNs();
  S().stamps.fetch_add(2, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(S().mutex);
  if (Record *r = SlotLocked(id, false)) {
    r->present_item_wall_ms = Ms(wall, S().boundary_wall);
    r->present_item_cpu_ms = Ms(cpu, S().boundary_cpu);
  }
  S().prev_closure_end_wall = wall;
  S().prev_closure_end_cpu = cpu;
}

}  // namespace tw2_timeline
