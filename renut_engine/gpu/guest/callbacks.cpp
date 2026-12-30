/**
 * @file    gpu/guest/callbacks.cpp
 */
#include "renut_engine/gpu/guest/callbacks.h"

#include <atomic>
#include <cstdio>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <thread>
#include <deque>
#include <mutex>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc.h>

#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/tw2de_renut_checks.h"  // tw2de (package 27c)
#include <fmt/format.h>
// 595 (audit A): RGPU_* goes to the REXLOG sink that never reaches the device log (591-594:
// zero [cb] lines in four runs), so callback reached-vs-run was never separable. Mirror the
// decisive [cb] lines through TW2_PortLog (the visible sink), same caps.
extern "C" void TW2_PortLog(const char* msg);
// work690-cpu: the port's resolver (src/rex_boot.cpp), nullptr when the
// address is not callable. ResolveIndirectFunction answers the
// InvalidFunctionTrap instead -- non-null, and calling it aborts --
// which is how the vblank pump died on 2026-12-16; this path had the
// same shape left in it.
extern "C" void* TW2_ResolveGuestFunction(uint32_t address);
extern "C" bool TW2_FlagFilePresent(const char* name);
namespace {
void CbPortLog(const std::string& s) { TW2_PortLog(s.c_str()); }
}  // namespace

// tw2de (2026-10-20, from sa2-nx): see g_waiting.
REXCVAR_DEFINE_BOOL(tw2de_renut_callbacks_fast, true, "Game/Enhancements",
                    "Renut's renderer: every draw, clear and resolve hook first runs the guest's GPU callbacks the "
                    "render thread has reached; with none waiting (nearly always) it returns without "
                    "taking the two locks it took to find that out. Off: the locks every time")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace renut::gpu {

namespace {

struct Callback {
  uint64_t seq = 0;
  u32 function = 0;
  u32 context = 0;
  // 591: when it was inserted, so a callback the render thread has not reached can say how long it has waited. Read
  // only by the diagnostic lines below; nothing branches on it.
  std::chrono::steady_clock::time_point inserted{};
};

std::mutex g_mutex;
std::deque<Callback> g_callbacks;  // inserted, not run yet, in order
uint64_t g_last_seq = 0;
// Set while a thread runs callbacks: they run one at a time, in order.
bool g_running = false;
// tw2de (2026-10-20, from sa2-nx, tw2de_renut_callbacks_fast): g_callbacks.size(), kept with it under g_mutex and read without it.
// A hook that reads 0 while another thread inserts one runs it at its next call; on the inserting thread the count is
// in program order.
std::atomic<size_t> g_waiting{0};
// Naming build: insert->run hold histogram (see callbacks.h).
std::atomic<uint64_t> g_cb_hold_buckets[6] = {};
std::atomic<uint64_t> g_cb_hold_count{0};
std::atomic<uint64_t> g_cb_hold_total_us{0};
// 597 (596 audit defect 2): in-flight callback, published before the guest
// call so a blocking callback names itself while it blocks (the >100 ms
// line only fires after return). Read by TW2_CbInFlightLine from the ticker.
std::atomic<uint64_t> g_inflight_seq{0};
std::atomic<u32> g_inflight_fn{0};
std::atomic<long long> g_inflight_since_ms{0};
// tw2de (2026-11-10): wakes the callback thread (WaitForCallbacks) when one is inserted.
std::condition_variable g_inserted_cv;

// 591: the two lines a callback standoff needs, and the reason they exist: a callback runs only once the render
// thread has passed its marker (render_thread.cpp:600-612), so a render thread parked inside an earlier item holds
// every callback behind it - and a guest fence that completes after that callback (render_thread.cpp:619-636) holds
// the guest thread that is waiting for it. Neither side leaves a line today: RunReadyCallbacks prints nothing on the
// way in or out, and the failure line below only prints when the address does not resolve. Capped so a healthy run
// stays quiet.
void NoteCallbackRun(const Callback &callback) {
  static std::atomic<unsigned> ran{0};
  const unsigned n = ran.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n > 16 && (n % 200) != 0)
    return;
  RGPU_INFO("[cb] callback {} at {:08X} (context {:08X}) run on tid {}", callback.seq, callback.function,
            callback.context,
            std::hash<std::thread::id>{}(std::this_thread::get_id()) % 100000);
  CbPortLog(fmt::format("[cb] callback {} at {:08X} (context {:08X}) RUN", callback.seq, callback.function,
                        callback.context));
}

void NoteCallbackNotReached(const Callback &front, uint64_t reached, size_t queued) {
  const long long waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - front.inserted)
                               .count();
  static std::atomic<unsigned> said{0};
  static std::atomic<long long> next_say_ms{0};
  const bool first = said.fetch_add(1, std::memory_order_relaxed) < 8;
  // While it stays unreached, once every two seconds: the first line says it is queued, the later ones say it is
  // still queued, which is the difference between a slow frame and a standoff.
  const bool due = waited >= 2000 && waited >= next_say_ms.load(std::memory_order_relaxed);
  if (!first && !due)
    return;
  if (due)
    next_say_ms.store(waited + 2000, std::memory_order_relaxed);
  RGPU_WARN("[cb] callback {} at {:08X} (context {:08X}) is queued but NOT reached: the render thread has passed "
            "{} of it, it has waited {} ms ({} callbacks queued)",
            front.seq, front.function, front.context, reached, waited, queued);
  CbPortLog(fmt::format("[cb] callback {} at {:08X} (context {:08X}) queued but NOT reached: render thread passed "
                        "{}, waited {} ms ({} queued)",
                        front.seq, front.function, front.context, reached, waited, queued));
}

} // namespace

void InsertCallback(u32 function, u32 context) {
  // 595: engagement proof - the first insert must be visible, or "no [cb]" again means nothing.
  static std::atomic<bool> first_insert{false};
  if (!first_insert.exchange(true, std::memory_order_relaxed))
    CbPortLog(fmt::format("[cb] InsertCallback first call fn {:08X} context {:08X}", function, context));
  uint64_t seq;
  {
    std::lock_guard lock(g_mutex);
    seq = ++g_last_seq;
    g_callbacks.push_back({seq, function, context, std::chrono::steady_clock::now()});
    g_waiting.store(g_callbacks.size(), std::memory_order_release);
  }
  g_inserted_cv.notify_all();  // tw2de (2026-11-10)
  // The linear textures of the work before it are read now, not when the
  // command list is submitted: after the callback the game may rewrite them
  // (the XMV player's frames).
  // tw2de (package 27c): the vertex fills too, for the same reason.
  tw2de::renut_gpu::checks::QueueKickFlush();
  render_thread::QueueCallbackMarker(seq);
}

bool WaitForCallbacks(std::chrono::milliseconds timeout) {
  std::unique_lock lock(g_mutex);
  return g_inserted_cv.wait_for(lock, timeout, [] { return !g_callbacks.empty(); });
}

size_t CallbackPending() { return g_waiting.load(std::memory_order_acquire); }

void CallbackHoldStats(uint64_t buckets[6], uint64_t *count, double *total_ms) {
  for (int i = 0; i < 6; ++i)
    buckets[i] = g_cb_hold_buckets[i].load(std::memory_order_relaxed);
  *count = g_cb_hold_count.load(std::memory_order_relaxed);
  *total_ms = double(g_cb_hold_total_us.load(std::memory_order_relaxed)) / 1000.0;
}

uint64_t LastCallback() {
  std::lock_guard lock(g_mutex);
  return g_last_seq;
}

std::atomic<int> g_hook_fast_paths{0};  // tw2de (from sa2-nx): callbacks.h

bool HookFastPathsInit() {
  const bool on = REXCVAR_GET(tw2de_renut_callbacks_fast);
  g_hook_fast_paths.store(on ? 1 : -1, std::memory_order_relaxed);
  return on;
}

void RunReadyCallbacks() {
  // 595: engagement proof, first entry only (before the fast-path return, so it fires even
  // when nothing is queued: that separates "never called" from "called, nothing ready").
  static std::atomic<bool> first_run{false};
  if (!first_run.exchange(true, std::memory_order_relaxed))
    CbPortLog("[cb] RunReadyCallbacks first call");
  if (HookFastPathsOn() && g_waiting.load(std::memory_order_acquire) == 0)
    return;  // tw2de (from sa2-nx): nothing inserted and not run
  const uint64_t reached = render_thread::CallbacksReached();
  std::vector<Callback> ready;
  // 591: the same early return as before, but it now says so outside the lock. Nothing branches on these.
  bool not_reached = false;
  Callback front{};
  size_t queued = 0;
  {
    std::lock_guard lock(g_mutex);
    if (g_running || g_callbacks.empty())
      return;
    if (g_callbacks.front().seq > reached) {
      not_reached = true;
      front = g_callbacks.front();
      queued = g_callbacks.size();
    } else {
      while (!g_callbacks.empty() && g_callbacks.front().seq <= reached) {
        ready.push_back(g_callbacks.front());
        g_callbacks.pop_front();
      }
      g_waiting.store(g_callbacks.size(), std::memory_order_release);
      g_running = true;
    }
  }
  if (not_reached) {
    NoteCallbackNotReached(front, reached, queued);
    return;
  }
  // 592 (audit C): completion is published per callback, not after the whole batch. Before,
  // CallbacksRun ran once at the end, so one blocking callback withheld every pending fence
  // gated on an earlier, already-finished callback in the same batch, and a fault/exception
  // path could leave g_running set with nothing published. The guard resets g_running on every
  // normal/exception exit; each finished callback publishes immediately and a slow one names
  // itself, so a blocking callback is distinguishable from a finished one in the log.
  struct RunningGuard {
    ~RunningGuard() {
      std::lock_guard lock(g_mutex);
      g_running = false;
    }
  } running_guard;
  for (const Callback &callback : ready) {
    {  // naming build: hold = insert -> run start
      const double hold_ms = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - callback.inserted)
                                 .count();
      const int bucket = hold_ms < 0.5 ? 0 : hold_ms < 1 ? 1 : hold_ms < 2 ? 2
                         : hold_ms < 4 ? 3 : hold_ms < 8 ? 4 : 5;
      g_cb_hold_buckets[bucket].fetch_add(1, std::memory_order_relaxed);
      g_cb_hold_count.fetch_add(1, std::memory_order_relaxed);
      g_cb_hold_total_us.fetch_add(uint64_t(hold_ms * 1000.0), std::memory_order_relaxed);
    }
    NoteCallbackRun(callback);
    const auto cb_start = std::chrono::steady_clock::now();
    g_inflight_seq.store(callback.seq, std::memory_order_relaxed);
    g_inflight_fn.store(callback.function, std::memory_order_relaxed);
    g_inflight_since_ms.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(cb_start.time_since_epoch()).count(),
        std::memory_order_relaxed);
    // work690-cpu: resolve through the nullptr-safe port resolver,
    // cached per thread by address. The uncached form took the
    // dispatcher's recursive mutex (GetFunction) for every callback
    // -- the mutex guest threads have parked on for whole runs --
    // to re-derive the same answer for the same few addresses.
    // thread_local, so no new lock and no cross-thread pair race;
    // a re-registered address is the only stale case and this port
    // loads one title. Escape restores per-callback resolution
    // (still nullptr-safe: the trap answer is never restored).
    static const bool no_resolve_cache =
        TW2_FlagFilePresent("tw2-no-callback-resolve-cache.txt");
    thread_local uint32_t cached_addr = 0;
    thread_local PPCFunc *cached_fn = nullptr;
    PPCFunc *function = nullptr;
    if (!no_resolve_cache && cached_addr == callback.function) {
      function = cached_fn;
    } else {
      function = reinterpret_cast<PPCFunc *>(
          TW2_ResolveGuestFunction(callback.function));
      if (!no_resolve_cache && function != nullptr) {
        cached_addr = callback.function;
        cached_fn = function;
      }
    }
    if (!function) {
      RGPU_ERROR("InsertCallback: no guest function at {:08X}", callback.function);
      static std::atomic<u32> said_unresolved{0};
      if (said_unresolved.exchange(callback.function,
                                   std::memory_order_relaxed) !=
          callback.function)
        CbPortLog(fmt::format(
            "[cb] callback {} at {:08X} is not a registered guest "
            "function; skipped, completion still published",
            callback.seq, callback.function));
    } else {
      rex::ppc::GuestToHostFunction<void>(function, callback.context);
    }
    const long long cb_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - cb_start)
                                .count();
    if (cb_ms > 100) {
      RGPU_WARN("[cb] callback {} at {:08X} (context {:08X}) took {} ms; publishing its completion now",
                callback.seq, callback.function, callback.context, cb_ms);
      CbPortLog(fmt::format("[cb] callback {} at {:08X} took {} ms; publishing completion now", callback.seq,
                            callback.function, cb_ms));
    }
    g_inflight_seq.store(0, std::memory_order_relaxed);
    render_thread::CallbacksRun(callback.seq);
  }
}

// 597: one line when a callback has been in flight > 2 s, else empty string.
// Called from the rex_boot ticker (weak extern there would need a decl;
// this TU and rex_boot are both renut, so a plain extern "C" is enough).
extern "C" const char* TW2_CbInFlightLine() {
  static char line[192];
  const uint64_t seq = g_inflight_seq.load(std::memory_order_relaxed);
  if (seq == 0) {
    line[0] = '\0';
    return line;
  }
  const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
  const long long age = now_ms - g_inflight_since_ms.load(std::memory_order_relaxed);
  if (age < 2000) {
    line[0] = '\0';
    return line;
  }
  std::snprintf(line, sizeof(line), "[cb] callback %llu at %08X IN FLIGHT for %lld ms (blocking callback?)",
                static_cast<unsigned long long>(seq), g_inflight_fn.load(std::memory_order_relaxed),
                age);
  return line;
}

} // namespace renut::gpu
