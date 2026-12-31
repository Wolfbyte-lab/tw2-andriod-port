// tw2de (2026-10-19, latency batch 3): see display_sync.h. After futari-nx's futari_vblank_display_sync and
// futari_vblank_phase_auto (the user's own port, docs/futari-notes.md "Input lag"), for a game paced by the frame
// limiter rather than by its vertical blank, whose frames take more than one refresh from release to image.
#include "renut_engine/display_sync.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <stdexcept>  // work969

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/frame_latency.h>
#include <rex/logging.h>
#include <rex/platform.h>

#include "me/me_platform_compat.h"  // RexSwitchPinCurrentThreadToCore and the priority helper
#include "renut_engine/frame_timing.h"  // tw2de (2026-11-05)
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"  // StartLongLivedThread

#if REX_PLATFORM_SWITCH
#include <switch.h>  // viGetDisplayVsyncEvent
#endif

#if defined(__ANDROID__)
#include <android/choreographer.h>  // tw2de (2026-12-29): AChoreographer, the display's refresh on Android
#include <android/looper.h>         // the looper its callbacks are dispatched through
#include <dlfcn.h>                  // work1021b: AChoreographer_registerRefreshRateCallback via dlsym
#endif

// tw2de (2026-12-29): the tw2-*.txt flags (src/tw2_graphics_selftest.cpp): this file's escapes.
extern "C" bool TW2_FlagFilePresent(const char* name);

REXCVAR_DEFINE_BOOL(tw2de_display_sync, false, "Game/Enhancements",
                    "OFF by default (2026-10-19): in Ryujinx every run with the thread active stalled or hung (runs 65, "
                    "67, 68), the runs without it did not; to be tried on the console with configs/"
                    "tw2de_display_sync_on.toml. Latency batch 3 (2026-10-19, the Switch): a thread follows the display's refresh (its vsync "
                    "event); the frame limiter (frame_cap) releases each frame at a refresh plus a phase instead of on "
                    "its own timer, whose phase to the display slid (an image finished just after a refresh waited "
                    "almost a whole refresh more; now and then one was shown three refreshes and the next one). A frame "
                    "that ends late is released at once, as before. The [display] line every 10 s gives present -> "
                    "display and input -> display (renut_engine/display_sync.cpp)");
REXCVAR_DEFINE_BOOL(tw2de_display_phase_auto, true, "Game/Enhancements",
                    "tw2de_display_sync: the phase found by measurement: as late after the refresh as the frames' "
                    "images still reach the display at the refresh they reached before (0.25 ms later every 90 frames "
                    "in time, 2 ms earlier at one that is not, and no later than that for a minute)");
REXCVAR_DEFINE_INT32(tw2de_display_phase_max_us, 12000, "Game/Enhancements",
                     "tw2de_display_phase_auto: the latest it puts the release after the refresh (microseconds)")
    .range(0, 16000);
REXCVAR_DEFINE_INT32(tw2de_display_phase_us, 0, "Game/Enhancements",
                     "tw2de_display_sync with tw2de_display_phase_auto off: the release this long after the refresh "
                     "(microseconds)")
    .range(0, 16000);

#if REX_PLATFORM_SWITCH
// tw2de (2026-10-20): libnx's default window (default_window.o: __nx_win_init, __nx_win_exit, nwindowGetDefault)
// done here, the same calls in the same order (from its disassembly), so its display gives the refresh thread below
// its vsync event. A second viOpenDefaultDisplay in the process failed on the console (package 36i's logs: "cannot
// open the display"), the display being libnx's already. Defining all three keeps default_window.o out of the link;
// libnx's init.o calls the two through its weak references as before.
namespace {
ViDisplay g_win_display;
ViLayer g_win_layer;
NWindow g_win;
std::atomic<bool> g_win_ready{false};
}  // namespace

extern "C" {
NWindow *nwindowGetDefault(void) { return &g_win; }

void __nx_win_init(void) {
  Result rc = viInitialize(ViServiceType_Default);
  if (R_SUCCEEDED(rc)) {
    rc = viOpenDisplay("Default", &g_win_display);
    if (R_SUCCEEDED(rc)) {
      rc = viCreateLayer(&g_win_display, &g_win_layer);
      if (R_SUCCEEDED(rc)) {
        rc = viSetLayerScalingMode(&g_win_layer, ViScalingMode_FitToLayer);
        if (R_SUCCEEDED(rc))
          rc = nwindowCreateFromLayer(&g_win, &g_win_layer);
        if (R_SUCCEEDED(rc)) {
          nwindowSetDimensions(&g_win, 1280, 720);
          g_win_ready.store(true, std::memory_order_release);
          return;
        }
        viCloseLayer(&g_win_layer);
      }
      viCloseDisplay(&g_win_display);
    }
    viExit();
  }
  diagAbortWithResult(0x2559);  // MAKERESULT(Module_Libnx, LibnxError_BadGfxInit), as libnx
}

void __nx_win_exit(void) {
  g_win_ready.store(false, std::memory_order_release);
  nwindowClose(&g_win);
  viCloseLayer(&g_win_layer);
  viCloseDisplay(&g_win_display);
  viExit();
}
}  // extern "C"
#endif

namespace tw2de::display_sync {
namespace {

uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

constexpr int kVsyncThreadPriority = 0x2C;  // the render thread's: it wakes at each refresh and does little
constexpr int kVsyncThreadCore = 2;         // the background core (the game and render threads run on 0 and 1)
constexpr uint64_t kGridStaleNs = 100'000'000ull;  // no refresh for 100 ms: the limiter's own timer
constexpr uint32_t kGoodFrames = 90;               // 3 s at 30 fps in time: the phase 0.25 ms later
constexpr uint64_t kPhaseStepNs = 250'000ull;
constexpr uint64_t kPhaseBackNs = 2'000'000ull;
constexpr uint64_t kHoldNs = 60'000'000'000ull;    // after a miss, no later than the phase it left, for a minute
constexpr uint32_t kFloorFrames = 32;              // the refresh count a frame takes: the least of the last 32
// tw2de (2026-12-29): the least gap taken for a refresh (a guard against an event or a callback that did not clear).
// The Switch's vsync event comes at the display's rate, 60 Hz (8 ms); the Choreographer at a panel's, 120 Hz (4 ms).
#if defined(__ANDROID__)
constexpr uint64_t kMinRefreshGapNs = 4'000'000ull;
#else
constexpr uint64_t kMinRefreshGapNs = 8'000'000ull;
#endif

std::atomic<bool> g_running{false};
// tw2de (2026-10-27): the display's refreshes counted for the game's vblank pump (WaitRefresh), whatever
// tw2de_display_sync says.
std::mutex g_refresh_mutex;
std::condition_variable g_refresh_cv;
uint64_t g_refresh_count = 0;  // under g_refresh_mutex
std::atomic<uint64_t> g_last_vsync{0};  // the latest refresh (steady_clock ns)
std::atomic<uint64_t> g_period{0};      // the refresh period (ns), averaged
// work1021b: the panel's own vsync period from
// AChoreographer_registerRefreshRateCallback (API 30+), 0 = none
// reported / escape tw2-no-refresh-rate-cb.txt. NoteRefreshAt snaps
// its estimate to this when the observed gap agrees (see there).
std::atomic<uint64_t> g_reported_period{0};
std::atomic<uint64_t> g_phase{0};       // the release after the refresh (ns)

// The limiter's releases, by the Swap of the frame each released.
struct Release {
  uint64_t swap = 0;
  uint64_t at = 0;
  uint64_t anchor = 0;  // the refresh the release is a phase after (0: not anchored, a late frame)
};
constexpr uint32_t kReleases = 64;
Release g_releases[kReleases];

// Presented frames not yet seen on the display (the display thread's, but NotePresented adds).
struct Shown {
  uint64_t swap = 0;
  uint64_t present_index = 0;
  uint64_t present_ns = 0;
  uint64_t input_ns = 0;
  uint64_t anchor = 0;
};
constexpr uint32_t kShown = 8;
std::mutex g_mutex;  // g_shown*, g_releases, the sums: a few times a frame
Shown g_shown[kShown];
uint32_t g_shown_head = 0, g_shown_count = 0;

struct Sum {
  uint64_t n = 0;
  double total = 0, max = 0;
  void Add(double ms) {
    ++n;
    total += ms;
    max = std::max(max, ms);
  }
  double Mean() const { return n ? total / double(n) : 0.0; }
};
Sum g_present_display, g_input_display, g_release_display;
uint64_t g_refreshes = 0, g_superseded = 0, g_misses = 0, g_misses_total = 0, g_phase_ups = 0;
uint64_t g_refreshes_with_image = 0;
// Diagnostics (2026-10-19, emulator runs 65 and 67 stalled with the display's refresh followed): the slowest fence test
// and the longest release wait asked for since the last report.
std::atomic<uint64_t> g_fence_test_max_ns{0}, g_release_wait_max_ns{0}, g_release_clamped{0};

// The phase (the display thread's).
uint32_t g_floor[kFloorFrames];
uint32_t g_floor_next = 0, g_floor_count = 0;
uint32_t g_good = 0;
uint64_t g_ceiling = 0, g_hold_until = 0;

double Ms(uint64_t from, uint64_t to) { return to > from ? double(to - from) / 1e6 : 0.0; }

// A displayed frame's refresh count from its anchor: the phase's measurement. Requires g_mutex.
void PhaseFrame(uint32_t refreshes, uint64_t now) {
  if (!REXCVAR_GET(tw2de_display_phase_auto))
    return;
  const uint64_t max = uint64_t(REXCVAR_GET(tw2de_display_phase_max_us)) * 1000;
  if (g_hold_until && now > g_hold_until) {
    g_hold_until = 0;
    g_ceiling = max;
  }
  if (!g_hold_until)
    g_ceiling = max;
  uint32_t floor = refreshes;
  for (uint32_t i = 0; i < g_floor_count; ++i)
    floor = std::min(floor, g_floor[i]);
  g_floor[g_floor_next] = refreshes;
  g_floor_next = (g_floor_next + 1) % kFloorFrames;
  g_floor_count = std::min(g_floor_count + 1, kFloorFrames);
  const uint64_t phase = g_phase.load(std::memory_order_relaxed);
  if (refreshes > floor && g_floor_count > 1) {
    // Its image reached the display a refresh later than the frames before: back off, and stay there a while. The
    // frames from here make the floor again (a scene that needs a refresh more settles at it).
    ++g_misses;
    ++g_misses_total;
    const uint64_t back = phase > kPhaseBackNs ? phase - kPhaseBackNs : 0;
    g_phase.store(back, std::memory_order_relaxed);
    g_ceiling = back;
    g_hold_until = now + kHoldNs;
    g_good = 0;
    g_floor_count = 0;
    g_floor_next = 0;
    return;
  }
  if (++g_good >= kGoodFrames) {
    g_good = 0;
    const uint64_t up = std::min(phase + kPhaseStepNs, g_ceiling);
    if (up > phase) {
      g_phase.store(up, std::memory_order_relaxed);
      ++g_phase_ups;
    }
  }
}

// At a refresh: the newest presented frame whose GPU work is done is the one the display shows from it; older ones
// not shown yet never are. The fences are tested without g_mutex (NotePresented takes it on the render thread at every
// present): the frames are copied out first and found again by their present index.
void AtRefresh(uint64_t now, uint64_t period) {
  uint64_t indices[kShown];
  uint32_t count = 0;
  {
    std::lock_guard lock(g_mutex);
    ++g_refreshes;
    for (uint32_t k = 0; k < g_shown_count; ++k)
      indices[count++] = g_shown[(g_shown_head + k) % kShown].present_index;
  }
  uint64_t done_index = 0;
  for (uint32_t k = 0; k < count; ++k) {
    // -1 (unknown): too old to matter, or no fences (not the deko3d back end): taken as done.
    const uint64_t t0 = NowNs();
    const int done = renut::gpu::Video::PresentDone(indices[k]);
    const uint64_t took = NowNs() - t0;
    if (took > g_fence_test_max_ns.load(std::memory_order_relaxed))
      g_fence_test_max_ns.store(took, std::memory_order_relaxed);
    if (done == 0)
      break;  // in order on one queue: the later ones are not done either
    done_index = indices[k];
  }
  if (!done_index)
    return;
  std::lock_guard lock(g_mutex);
  int newest = -1;
  for (uint32_t k = 0; k < g_shown_count; ++k) {
    if (g_shown[(g_shown_head + k) % kShown].present_index == done_index) {
      newest = int(k);
      break;
    }
  }
  if (newest < 0)
    return;  // dropped meanwhile (eight presents without a refresh)
  ++g_refreshes_with_image;
  g_superseded += uint64_t(newest);
  const Shown s = g_shown[(g_shown_head + uint32_t(newest)) % kShown];
  g_shown_head = (g_shown_head + uint32_t(newest) + 1) % kShown;
  g_shown_count -= uint32_t(newest) + 1;
  g_present_display.Add(Ms(s.present_ns, now));
  if (s.input_ns)
    g_input_display.Add(Ms(s.input_ns, now));
  if (s.anchor && period) {
    g_release_display.Add(Ms(s.anchor, now));
    const double refreshes = double(now - s.anchor) / double(period);
    PhaseFrame(uint32_t(std::lround(refreshes)), now);
  }
}

// One refresh seen, from whichever source (the Switch's vsync event, the Android Choreographer): the period, the count
// the game's vblank pump waits on (WaitRefresh), the timing log's grid, and the phase report. tw2de (2026-12-29).
void NoteRefreshAt(uint64_t now, double &period, uint64_t &last, bool limiter) {
  if (last) {
    const uint64_t gap = now - last;
    if (gap < kMinRefreshGapNs)
      return;  // a guard: an event that did not clear
    // work837: a sustained gap far from the period is a panel rate change, not a
    // missed wake. The averaging below divides the gap by the rounded refresh
    // count, so an exact halving (120 -> 60 Hz: gap 16.67 ms, period 8.33 ms,
    // count 2) leaves the period at 8.33 ms forever: RefreshPeriodNs then
    // credits half the elapsed time per refresh and the guest vblanks run at
    // 30 Hz (harness837.py). Eight like gaps in a row cannot be eight missed
    // wakes; take the gap as the period. An isolated miss keeps the old path.
    static int rate_streak = 0;
    static double rate_gap = 0.0;
    // work1021b proven estimator lag: a 120<->90 Hz panel change
    // (119.70 -> 89.79 Hz seen in gameplay, 687) puts the gap/period
    // ratio at 1.33 (or 0.75), inside the dead zone below, so the
    // /64 averaging alone takes ~120 refreshes (~1.2 s) to converge
    // and the guest-vblank credit (device.cpp: credited =
    // refreshes * RefreshPeriodNs) runs at ~45 Hz (or ~80 Hz the
    // other way) meanwhile, stretching (or compressing) the game's
    // 2-vblank limiter after every rate change. The panel reports
    // its exact vsync period through the refresh-rate callback;
    // snap to it, but only when this gap agrees with the report
    // within 12.5% (half the 120/90 separation, so a stale 90 Hz report cannot snap a true 120 Hz gap): a stale/spurious report then never overrides the
    // gap evidence, and a missed wake (gap = 2 periods) does not
    // snap either. Escape tw2-no-refresh-rate-cb.txt leaves
    // g_reported_period at 0 and this branch inert.
    const uint64_t reported = g_reported_period.load(std::memory_order_relaxed);
    if (reported && std::abs(double(gap) - double(reported)) < double(reported) * 0.125 &&
        std::abs(double(reported) - period) > period * 0.02) {
      period = double(reported);
      rate_streak = 0;
    } else if (double(gap) > period * 1.5 || double(gap) < period * 0.75) {
      rate_streak = std::abs(double(gap) - rate_gap) < period * 0.25 ? rate_streak + 1 : 1;
      rate_gap = double(gap);
      if (rate_streak >= 8) {
        period = double(gap);
        rate_streak = 0;
      }
    } else {
      rate_streak = 0;
      // One refresh apart (not two after a missed wake): the period, averaged over about a second.
      const double refreshes = std::max(1.0, std::round(double(gap) / period));
      if (refreshes <= 4.0)
        period += (double(gap) / refreshes - period) / 64.0;
    }
  }
  last = now;
  g_period.store(uint64_t(period), std::memory_order_relaxed);
  g_last_vsync.store(now, std::memory_order_release);
  uint64_t refresh_index;
  {
    std::lock_guard<std::mutex> lock(g_refresh_mutex);
    refresh_index = ++g_refresh_count;
  }
  g_refresh_cv.notify_all();
  tw2de::frame_timing::NoteRefresh(refresh_index, now);  // tw2de (2026-11-05, tw2de_diag_vsync_timing)
  if (limiter)
    AtRefresh(now, uint64_t(period));
}

void Run() {
#if REX_PLATFORM_SWITCH
  const bool priority_ok = RexSwitchSetCurrentThreadPriorityOk(kVsyncThreadPriority);
  const bool core_ok = RexSwitchPinCurrentThreadToCore(kVsyncThreadCore);
  // 2026-10-20: the default window's display (opened by __nx_win_init above); a display of its own only without it.
  ViDisplay own{};
  ViDisplay *display = g_win_ready.load(std::memory_order_acquire) ? &g_win_display : nullptr;
  Event vsync{};
  if (!display) {
    const Result rc = viOpenDefaultDisplay(&own);
    if (R_FAILED(rc)) {
      REXLOG_WARN("[display] cannot open the display (0x{:X}): the frame limiter keeps its own timer "
                  "(tw2de_display_sync)", rc);
      return;
    }
    display = &own;
  }
  if (const Result rc = viGetDisplayVsyncEvent(display, &vsync); R_FAILED(rc)) {
    REXLOG_WARN("[display] no vsync event from the display (0x{:X}): the frame limiter keeps its own timer "
                "(tw2de_display_sync)", rc);
    if (display == &own)
      viCloseDisplay(&own);
    return;
  }
  // tw2de (2026-10-27): the thread runs for the game's vblank pump (WaitRefresh) too; the frame limiter's part
  // (the release grid, the phase and the [display] report) only with tw2de_display_sync.
  const bool limiter = REXCVAR_GET(tw2de_display_sync);
  if (!limiter)
    REXLOG_INFO("[display] the game's vblanks follow the display's refresh (thread at priority 0x{:X}{}, core {}{})",
                kVsyncThreadPriority, priority_ok ? "" : " NOT accepted", kVsyncThreadCore,
                core_ok ? "" : " NOT accepted");
  g_phase.store(REXCVAR_GET(tw2de_display_phase_auto) ? 0 : uint64_t(REXCVAR_GET(tw2de_display_phase_us)) * 1000,
                std::memory_order_relaxed);
  if (limiter)
  REXLOG_INFO("[display] the frame limiter follows the display's refresh (tw2de_display_sync), the phase {} "
              "(thread at priority 0x{:X}{}, core {}{})",
              REXCVAR_GET(tw2de_display_phase_auto)
                  ? fmt::format("found by measurement, at most {} us (tw2de_display_phase_auto)",
                                REXCVAR_GET(tw2de_display_phase_max_us))
                  : fmt::format("{} us (tw2de_display_phase_us)", REXCVAR_GET(tw2de_display_phase_us)),
              kVsyncThreadPriority, priority_ok ? "" : " NOT accepted", kVsyncThreadCore, core_ok ? "" : " NOT accepted");
  g_running.store(limiter, std::memory_order_release);
  uint64_t last = 0;
  double period = 1e9 / 60.0;
  for (;;) {
    // 100 ms: should the display stop refreshing (sleep mode), the grid goes stale and the limiter uses its timer.
    if (R_FAILED(eventWait(&vsync, 100'000'000ull)))
      continue;
    eventClear(&vsync);
    NoteRefreshAt(NowNs(), period, last, limiter);
  }
#endif
}

}  // namespace

#if defined(__ANDROID__)
// tw2de (2026-12-29): the display's refresh on Android. There is no vsync event to wait on (the Switch's path above),
// so this asks the Choreographer for a callback at the display's next frame and notes that frame's vsync time as a
// refresh. The game's vblank pump (device.cpp StartVblankPump) waits on these, so its frame starts land on the panel's
// refresh instead of on a 60 Hz timer free-running against it: the same phase every frame, so every frame is shown the
// same number of refreshes. Escape tw2-no-display-refresh.txt (the timer as before).
void AndroidFrame(int64_t frame_time_ns, void *data) {
  auto *choreographer = static_cast<AChoreographer *>(data);
  static uint64_t last = 0;
  static double period = 1e9 / 60.0;
  static std::atomic<uint32_t> lines{0};
  // work837: limiter=false, as on the Switch with tw2de_display_sync off.
  // g_running is never set on Android, so NotePresented/NextRelease/Report
  // are dead here and AtRefresh's shown queue is always empty; passing true
  // only ran that empty queue every refresh. Enabling the limiter on
  // Android is a separate, unproven step, not this consistency fix.
  // work1010c census (log-only, escape tw2-no-sched-census.txt): dispatch
  // delay = now - the frame's scheduled vsync stamp. NoteRefreshAt credits
  // the stamp, but the vblank pump wakes at dispatch, so this delay is
  // guest-vblank phase error the period maths cannot see. Buckets at
  // 1/2/4/8 ms plus max, one line per 1200 refreshes. Kill: max under 2 ms
  // over a gameplay window means this thread's placement is not a lever.
  {
    static const bool no_sched_census =
        TW2_FlagFilePresent("tw2-no-sched-census.txt");
    static uint64_t census_n = 0, census_future = 0, census_max_us = 0;
    static uint64_t census_over[4] = {};
    if (!no_sched_census) {
      const int64_t delay_ns =
          int64_t(NowNs()) - frame_time_ns;
      ++census_n;
      if (delay_ns < 0) {
        ++census_future;
      } else {
        const uint64_t us = uint64_t(delay_ns) / 1000;
        census_max_us = std::max(census_max_us, us);
        const uint64_t edges[4] = {1000, 2000, 4000, 8000};
        for (int i = 0; i < 4; ++i)
          if (us > edges[i])
            ++census_over[i];
      }
      if (census_n >= 1200) {
        REXLOG_INFO("[sched-census] refresh dispatch {}: over1ms {} over2ms "
                    "{} over4ms {} over8ms {} max {:.3f} ms future-stamp {} "
                    "(escape tw2-no-sched-census.txt)",
                    census_n, census_over[0], census_over[1], census_over[2],
                    census_over[3], double(census_max_us) / 1000.0,
                    census_future);
        census_n = census_future = census_max_us = 0;
        census_over[0] = census_over[1] = census_over[2] = census_over[3] = 0;
      }
    }
  }
  NoteRefreshAt(uint64_t(frame_time_ns), period, last, false);
  // At the start and every 10 s: the measured rate, so a run says the source works without the timing log.
  const uint32_t n = lines.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n == 1 || n % 1200 == 0) {
    const uint64_t measured = g_period.load(std::memory_order_relaxed);
    REXLOG_INFO("[display] refresh {:.2f} Hz ({:.3f} ms), {} refreshes seen (Choreographer; escape "
                "tw2-no-display-refresh.txt)",
                measured ? 1e9 / double(measured) : 0.0, double(measured) / 1e6,
                static_cast<unsigned long long>(n));
  }
  AChoreographer_postFrameCallback(choreographer, AndroidFrame, choreographer);
}

// work1021b: AChoreographer_refreshRateCallback (API 30+): the
// display's exact vsync period, dispatched on rate change (and once
// on registration). Stored for NoteRefreshAt's snap; logged so a
// rate change and its engagement are provable from one log. Range
// guard 4-25 ms (40-240 Hz): anything else is not a panel period
// this pump should credit.
void AndroidRefreshRate(int64_t vsync_period_ns, void * /*data*/) {
  if (vsync_period_ns < 4'000'000 || vsync_period_ns > 25'000'000)
    return;
  g_reported_period.store(uint64_t(vsync_period_ns), std::memory_order_relaxed);
  static std::atomic<uint32_t> lines{0};
  if (lines.fetch_add(1, std::memory_order_relaxed) < 64)
    REXLOG_INFO("[refresh-rate-cb] panel vsync period {:.3f} ms ({:.2f} Hz) "
                "(escape tw2-no-refresh-rate-cb.txt)",
                double(vsync_period_ns) / 1e6, 1e9 / double(vsync_period_ns));
}

void RunAndroid() {
  // work1010c: opt-in placement under tw2-sched-boost.txt, the Android
  // translation of the Switch vsync thread (render priority, background
  // core). Default exactly as shipped: floating, nice 0.
  if (tw2de::renut_gpu::SchedBoostOn())
    tw2de::renut_gpu::PinCurrentThreadAndroid("refresh", 1, -4);
  else
    tw2de::renut_gpu::PrioCensusCurrentThread("refresh");  // work1013a census, log-only
  // A Looper on this thread: the Choreographer dispatches its callbacks through it.
  if (!ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS)) {
    REXLOG_WARN("[display] no looper on the refresh thread: the game's vblanks keep their 60 Hz timer");
    return;
  }
  AChoreographer *choreographer = AChoreographer_getInstance();
  if (!choreographer) {
    REXLOG_WARN("[display] no Choreographer: the game's vblanks keep their 60 Hz timer");
    return;
  }
  // work1021b: register for exact refresh-rate changes (API 30+,
  // dlsym so older/minSdk loads still work; absent symbol or the
  // escape leaves the gap estimator exactly as before).
  if (!TW2_FlagFilePresent("tw2-no-refresh-rate-cb.txt")) {
    using RegisterFn = void (*)(AChoreographer *,
                                void (*)(int64_t, void *), void *);
    void *sym = dlsym(RTLD_DEFAULT, "AChoreographer_registerRefreshRateCallback");
    if (!sym) {
      if (void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL))
        sym = dlsym(lib, "AChoreographer_registerRefreshRateCallback");
    }
    if (sym) {
      reinterpret_cast<RegisterFn>(sym)(choreographer, &AndroidRefreshRate, nullptr);
      REXLOG_INFO("[refresh-rate-cb] registered (escape tw2-no-refresh-rate-cb.txt)");
    } else {
      REXLOG_INFO("[refresh-rate-cb] symbol absent (pre-API30): gap estimator only");
    }
  }
  AChoreographer_postFrameCallback(choreographer, AndroidFrame, choreographer);
  for (;;) {
    int fd = -1, events = 0;
    void *data = nullptr;
    // work898: a looper error is not a wakeup. Ignoring the result spun
    // this thread at 100% of a core forever if the looper broke, competing
    // with the guest/render threads it exists to pace. End the thread
    // instead: WaitRefresh times out and RefreshPeriodNs goes stale, so
    // the vblank pump falls back to its 60 Hz timer as designed.
    if (ALooper_pollOnce(-1, &fd, &events, &data) == ALOOPER_POLL_ERROR) {
      REXLOG_WARN("[display] refresh looper error: the game's vblanks keep their 60 Hz timer");
      return;
    }
  }
}
#endif

void Start() {
  // work933: the refresh thread is an optimisation with a designed
  // fallback (WaitRefresh timeout + stale period -> the vblank pump's
  // 60 Hz timer, as the looper-error path already relies on). A
  // thread-creation failure throwing out of here instead crashed the
  // device-creation caller; catch it, and leave the once_flag unset
  // (call_once does not latch on a throw) so a later Start retries.
  try {
#if REX_PLATFORM_SWITCH
    // tw2de (2026-10-27): always (the game's vblank pump follows it); the limiter's part with tw2de_display_sync.
    static std::once_flag once;
    std::call_once(once, [] { if (!tw2de::renut_gpu::StartLongLivedThread(&Run, 128 * 1024)) throw std::runtime_error("refresh thread"); });  // work969
#elif defined(__ANDROID__)
    // tw2de (2026-12-29): the same, from the Choreographer (RunAndroid above).
    if (TW2_FlagFilePresent("tw2-no-display-refresh.txt")) {
      REXLOG_INFO("[display] tw2-no-display-refresh.txt: the game's vblanks keep their 60 Hz timer");
      return;
    }
    static std::once_flag once;
    std::call_once(once, [] { if (!tw2de::renut_gpu::StartLongLivedThread(&RunAndroid, 128 * 1024)) throw std::runtime_error("refresh thread"); });  // work969
#endif
  } catch (...) {
    REXLOG_WARN("[display] could not create the refresh thread: the game's vblanks keep their 60 Hz timer");
  }
}

uint64_t WaitRefresh(uint64_t seen, uint64_t timeout_ns) {
  std::unique_lock<std::mutex> lock(g_refresh_mutex);
  g_refresh_cv.wait_for(lock, std::chrono::nanoseconds(timeout_ns), [seen] { return g_refresh_count != seen; });
  return g_refresh_count;
}

uint64_t RefreshPeriodNs() {
  // tw2de (2026-10-29): only while refreshes come (the last one less than a second ago).
  const uint64_t vsync = g_last_vsync.load(std::memory_order_acquire);
  const uint64_t now = NowNs();
  // work837: a vsync stamp at or ahead of now (the Choreographer's frame time
  // can sit a hair in the future) underflowed the unsigned age past 1 s, so
  // this returned 0 and the vblank pump skipped its rate scaling that turn
  // (a guest vblank per refresh). Ahead of now is fresh, not stale.
  if (!vsync || (now > vsync && now - vsync > 1'000'000'000ull))
    return 0;
  return g_period.load(std::memory_order_relaxed);
}

uint64_t NextRelease(uint64_t now, uint64_t previous, uint64_t frame_ns, bool *anchored) {
  *anchored = false;
  if (!g_running.load(std::memory_order_acquire))
    return 0;
  const uint64_t vsync = g_last_vsync.load(std::memory_order_acquire);
  const uint64_t period = g_period.load(std::memory_order_relaxed);
  if (!vsync || !period || now > vsync + kGridStaleNs)
    return 0;
  const uint64_t refreshes = std::max<uint64_t>(1, uint64_t(std::llround(double(frame_ns) / double(period))));
  const uint64_t frame = refreshes * period;
  // A frame that ended after its time: at once, as the timer did (no waiting for a later refresh: no 20 fps).
  if (previous && now >= previous + frame)
    return now;
  // The first refresh plus the phase at or after both now and half a refresh before the frame's time (the previous
  // release was a refresh plus the phase too, or a late one: the grid is found again here).
  const uint64_t phase = g_phase.load(std::memory_order_relaxed);
  const uint64_t earliest = std::max(now, previous ? previous + frame - period / 2 : now);
  const int64_t from = int64_t(earliest) - int64_t(vsync + phase);
  const int64_t n = from <= 0 ? -((-from) / int64_t(period)) : (from + int64_t(period) - 1) / int64_t(period);
  const int64_t at = int64_t(vsync + phase) + n * int64_t(period);
  const uint64_t release = uint64_t(std::max<int64_t>(at, int64_t(now)));
  const uint64_t wait = release - now;
  if (wait > g_release_wait_max_ns.load(std::memory_order_relaxed))
    g_release_wait_max_ns.store(wait, std::memory_order_relaxed);
  if (wait > frame + period) {
    // Never more than a frame and a refresh: a grid that came out wrong must not hold the game (a safety clamp).
    g_release_clamped.fetch_add(1, std::memory_order_relaxed);
    return now;
  }
  *anchored = true;
  return release;
}

void NoteRelease(uint64_t at, bool anchored) {
  if (!g_running.load(std::memory_order_acquire))
    return;
  const uint64_t swap = rex::latency::SwapCount() + 1;
  std::lock_guard lock(g_mutex);
  Release &r = g_releases[swap % kReleases];
  r.swap = swap;
  r.at = at;
  r.anchor = anchored ? at - std::min(at, g_phase.load(std::memory_order_relaxed)) : 0;
}

void NotePresented(uint64_t swap) {
  if (!g_running.load(std::memory_order_acquire))
    return;
  const uint64_t now = NowNs();
  const uint64_t index = renut::gpu::Video::PresentCount();
  const uint64_t input = rex::latency::InputTimeOf(swap);
  std::lock_guard lock(g_mutex);
  const Release &r = g_releases[swap % kReleases];
  Shown s;
  s.swap = swap;
  s.present_index = index;
  s.present_ns = now;
  s.input_ns = input;
  s.anchor = r.swap == swap ? r.anchor : 0;
  if (g_shown_count == kShown) {  // the display has not taken one for 8 presents: drop the oldest
    g_shown_head = (g_shown_head + 1) % kShown;
    --g_shown_count;
    ++g_superseded;
  }
  g_shown[(g_shown_head + g_shown_count) % kShown] = s;
  ++g_shown_count;
}

std::string Report() {
  if (!g_running.load(std::memory_order_acquire))
    return {};
  std::lock_guard lock(g_mutex);
  const uint64_t period = g_period.load(std::memory_order_relaxed);
  std::string line = fmt::format(
      "refresh {:.3f} ms, {} refreshes ({} with a new image); present -> display {:.1f} ms (max {:.1f}), input -> "
      "display {:.1f} ms (max {:.1f}), release -> display {:.1f} ms; {} images never shown (a newer one was ready "
      "first); phase {:.2f} ms after the refresh{}, {} misses ({} in all), {} steps later; slowest fence test {:.2f} "
      "ms, longest release wait {:.1f} ms, {} clamped",
      double(period) / 1e6, g_refreshes, g_refreshes_with_image, g_present_display.Mean(), g_present_display.max,
      g_input_display.Mean(), g_input_display.max, g_release_display.Mean(), g_superseded,
      double(g_phase.load(std::memory_order_relaxed)) / 1e6,
      g_hold_until ? fmt::format(" (held at most {:.2f} ms)", double(g_ceiling) / 1e6) : std::string(), g_misses,
      g_misses_total, g_phase_ups, double(g_fence_test_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
      double(g_release_wait_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
      g_release_clamped.exchange(0, std::memory_order_relaxed));
  g_present_display = g_input_display = g_release_display = Sum{};
  g_refreshes = g_refreshes_with_image = g_superseded = g_misses = g_phase_ups = 0;
  return line;
}

}  // namespace tw2de::display_sync
