/**
 * @file    gpu/backend/render_thread.cpp
 */
#include "renut_engine/gpu/render/draw.h"  // tw2de (2026-11-05): rtw ([rtwork])
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/lookahead.h"  // TW2 (2026-11-14, tw2de_lookahead)

#include <algorithm>
#include <atomic>
#include <chrono>  // work1012b: std::chrono was transitive only
#include <condition_variable>
#include <functional>  // work1012b: std::function was transitive only
#include <cstdio>  // build 639 [frame-pacing] line
#include <mutex>
#include <stdexcept>  // work969: render-thread creation failure
#include <thread>
#include <utility>
#include <fmt/format.h>
#include <string>
#include <rex/frame_latency.h>
#include <vector>

#include "src/tw2_frame_timeline.h"  // work1001 frame timeline census (log-only)
#include "renut_engine/perf/frame_stats.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/log.h"
// tw2de (2026-12-16): the port log, for the Swap's stall line (src/tw2_log.cpp; declared here rather than
// including its header, which pulls in android/log.h into the engine's own translation units).
extern "C" void TW2_PortLog(const char* msg);
extern "C" bool TW2_FlagFilePresent(const char* name);  // build 639 pacing escape
// Build 621: plume's driver-call breadcrumb (renut_plume/plume_vulkan.cpp),
// weak so a build without the Vulkan plume still links; null = unavailable.
extern "C" __attribute__((weak)) const char *TW2_PlumeStageName();
extern "C" __attribute__((weak)) long long TW2_PlumeStageAgeMs();
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"
#if defined(__SWITCH__)
#include "profiler/switch_cpu_profiler.h"  // tw2de (2026-10-24): MarkSlowFrameCompanion
#endif

#include <rex/cvar.h>
REXCVAR_DECLARE(bool, log_diagnostics);  // tw2de (2026-10-25): sdk/src/system/xobject.cpp

// tw2de (2026-10-20, from sa2-nx): see g_done_waiters and Run.
REXCVAR_DEFINE_BOOL(tw2de_renut_done_notify_waiters, true, "Game/Enhancements",
                    "Renut's render thread signals its work done (frames, fences, drains) only when a thread waits for "
                    "it: a signal is a kernel call on the Switch even with nobody waiting, and it made one after every "
                    "batch of work. Off: after every batch, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(tw2de_renut_prefetch_next, true, "Game/Enhancements",
                    "Renut's render thread asks for the next draw's capture (written on the game thread's core) to be "
                    "brought into its cache while it does the draw before it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(tw2de_renut_wake_batch, 16, "Game/Enhancements",
                     "Renut's render thread, when it has caught up and sleeps, is woken by the game's draws only once "
                     "this many are queued (each wake is a kernel call on both threads; the fourth console run woke it "
                     "for almost every draw). Every other item (frames, fences, resources), every wait for it and a "
                     "2 ms timer still wake it at once. 1 or less: every draw wakes it, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// TW2 (2026-11-12, from renut_nx_ultimate_base port 105: dishonored-nx's, sa2-nx's of 2026-10-28).
REXCVAR_DEFINE_BOOL(tw2de_renut_lockfree_queue, true, "Game/Enhancements",
                    "Renut's render thread takes its work from a lock-free ring (one compare-and-swap a push) instead "
                    "of a vector under the queue's mutex, which every draw of the game thread took and the render "
                    "thread took back (two lock round trips a draw on two cores, and the wake decision under the lock). "
                    "Same order, same wakes. Off: the mutex and the vector")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(tw2de_frames_ahead, 1, "Game/Enhancements",
                     "Frames the game may queue ahead of Renut's render thread before its Swap waits (1 as before; 2: "
                     "more overlap between the game's threads and the render thread, a frame more of input latency)")
    .range(0, 3)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(tw2de_renut_batch_clock, true, "Game/Enhancements",
                    "Renut's render thread reads the clock once per batch of work instead of once per item (about "
                    "1,800 items a frame in City Escape); its busy time per frame is the same sum")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace renut::gpu {
bool StepDeferredMemExportsIdle();  // tw2de (2026-10-28): render/draw.cpp
}

namespace renut::gpu::render_thread {

std::atomic<bool> g_idle_work{false};  // tw2de (2026-10-28): RequestIdleWork

namespace {

using Clock = std::chrono::steady_clock;

constexpr int32_t kNoTag = INT32_MIN;
struct Item {
  std::function<void()> work;
  bool locked = true;  // run with State().mutex held
  // TW2 (2026-11-14, tw2de_lookahead): its lookahead::Tag at prefetch[0] + tag_offset (in the padding: the ring's
  // slots stay one cache line).
  int32_t tag_offset = kNoTag;
  const void *prefetch[2] = {};  // tw2de (2026-10-20, from sa2-nx, tw2de_renut_prefetch_next): fetched while the item before runs
};

// The check below held on the console toolchain, whose libc++ lays std::function out in 16 bytes with the rest of
// Item falling inside its padding. Android's libc++ uses a different layout (32-byte std::function on arm64), so
// the padding slot is not guaranteed there and the assert cannot be a hard requirement on this target. The tag
// offset is still used consistently by lookahead, so correctness does not depend on it; only the prefetch
// optimisation loses its slot.
static_assert(sizeof(Item) <= sizeof(std::function<void()>) + 64, "the tag offset sits in Item's padding");

// tw2de (2026-10-20, from sa2-nx, tw2de_renut_prefetch_next): the next item's data into the cache (its first lines).
inline void PrefetchItem(const Item &item) {
  if (const auto *a = static_cast<const char *>(item.prefetch[0])) {
    __builtin_prefetch(a);
    __builtin_prefetch(a + 64);
  }
  if (const auto *b = static_cast<const char *>(item.prefetch[1])) {
    __builtin_prefetch(b);
    __builtin_prefetch(b + 64);
    __builtin_prefetch(b + 128);
    __builtin_prefetch(b + 192);
  }
}

std::mutex g_mutex;
std::condition_variable g_work_cv;  // work queued, or stopping
// tw2de (tw2de_renut_queue_notify_idle): the render thread is in g_work_cv.wait (under g_mutex). A push notifies only
// then: on the Switch every notify is a kernel call, about 1,500 a frame from the game threads, most of them while the
// render thread is busy and not waiting. The render thread reads the queue under g_mutex before it sleeps, so a push
// it has not seen is never missed.
bool g_render_waiting = false;
std::condition_variable g_done_cv;  // work done: frames, fences, drains; or stopped
// tw2de (2026-10-20, from sa2-nx, tw2de_renut_done_notify_waiters): threads in g_done_cv's waits (under g_mutex). A done signal goes
// only when there is one: a waiter checks its condition under g_mutex before it counts itself and sleeps, and the
// state it waits for changes under g_mutex too, so no signal it needs is skipped.
int g_done_waiters = 0;
bool DoneNotifyAll() {
  static const bool on = REXCVAR_GET(tw2de_renut_done_notify_waiters);
  return !on;
}
// tw2de (2026-10-20, from sa2-nx, tw2de_renut_wake_batch): the draws queued before a sleeping render thread is woken (1: each).
size_t WakeBatch() {
  static const size_t n = size_t(std::max(1, int(REXCVAR_GET(tw2de_renut_wake_batch))));
  return n;
}
std::vector<Item> g_queue;

// TW2 (2026-11-12, renut_nx_ultimate_base port 105, tw2de_renut_lockfree_queue; dishonored-nx's, sa2-nx's of
// 2026-10-28): the queue as a bounded ring of kRingSlots items (D. Vyukov's bounded MPMC queue, with the render thread
// its one consumer). A push claims the next position with a compare-and-swap, moves its item into the slot and
// publishes it by the slot's sequence (release); the render thread takes the positions in order (acquire), runs each
// item in its slot and gives the slot back for the push kRingSlots positions later. The order is the order of the
// claims, as it was the order of the lock. A full ring makes a pusher wait for the render thread; the render thread
// itself runs its own item at once instead (logged: never expected). sa2-nx's console profile: the queue's locks
// 0.83 -> 0.18 ms a frame. Latched by Start before the thread is made and before g_started's release.
bool g_lockfree = false;
bool LockfreeOn() {
  return g_lockfree;
}
bool g_notify_idle = true;
size_t g_wake_batch = 16;
// sa2-nx: 16,384 slots (1 MB) and the slot kRingAhead positions on prefetched for writing by a push (32,768 without the
// prefetch was slower: every push's slot a line from memory).
constexpr uint64_t kRingSlots = uint64_t(1) << 14;
constexpr uint64_t kRingAhead = 8;
struct alignas(64) RingSlot {
  std::atomic<uint64_t> seq{0};
  Item item;
};
RingSlot *g_ring = nullptr;                      // made by Start, before the thread runs
alignas(64) std::atomic<uint64_t> g_enqueue{0};  // the next position a push claims (the items queued)
alignas(64) std::atomic<uint64_t> g_dequeue{0};  // the next position the render thread takes (its own)
std::atomic<bool> g_waiting{false};              // the render thread is going to sleep, or asleep, in g_work_cv
std::atomic<bool> g_accepting{false};            // started and not stopping: pushes go to the ring
// work898: pushes between the g_accepting check and publishing to the ring.
// Stop flips g_accepting and the render thread then exits once the ring is
// drained; without this count a pusher that read g_accepting true and was
// descheduled before claiming/publishing could publish into a ring nobody
// drains (the item, e.g. a fence completion, silently never runs). The
// mutex-queue path never had this: its check and Stop share g_mutex.
// Ordering: pusher fetch_add(seq_cst) then load g_accepting(seq_cst);
// Stop stores g_accepting(seq_cst) false; the exit path loads
// g_accepting(seq_cst)==false, then this count (seq_cst), then enqueue.
// A pusher that saw true therefore incremented before Stop's store, so the
// exit path either sees the count or the published position.
std::atomic<uint64_t> g_pushers_inflight{0};
inline bool RingReady(uint64_t pos) {
  return g_ring[pos & (kRingSlots - 1)].seq.load(std::memory_order_acquire) == pos + 1;
}
// The sleeping side's last look: sequentially consistent, ordered after its store of g_waiting.
inline bool RingReadySc(uint64_t pos) {
  return g_ring[pos & (kRingSlots - 1)].seq.load(std::memory_order_seq_cst) == pos + 1;
}
// bangaio-nx (via the base): set once Start's call_once has run; Push checks it first instead of std::call_once (a
// pthread_once call at every queued draw).
std::atomic<bool> g_started{false};
std::once_flag g_start_once;
std::thread::id g_thread_id;
bool g_running = false;   // the thread takes work
bool g_stopping = false;  // Stop: finish what is queued, then end
uint64_t g_items_queued = 0;
uint64_t g_items_done = 0;
uint64_t g_frames_queued = 0;
uint64_t g_frames_done = 0;
uint64_t g_fences_done = 0;  // fence completions written, plus callbacks reached
uint64_t g_callbacks_reached = 0;
uint64_t g_callbacks_run = 0;
// 595: highest callback seq whose marker has been queued (set in
// QueueCallbackMarker before the push, read under g_mutex by the escape).
// queued > reached means a callback marker is stuck behind queued work.
uint64_t g_callbacks_queued = 0;
// Fence completions waiting for their callbacks, in order.
struct PendingFence {
  u32 completion_va;
  u32 fence;
  uint64_t after_callback;
};
std::vector<PendingFence> g_pending_fences;

// Requires g_mutex.
void WriteFence(u32 completion_va, u32 fence) {
  // work898: the fence word is the guest's licence to reuse the memory the
  // queued work read in place (render_thread.h). A plain store may become
  // visible before those prior loads complete on ARM64 (load->store
  // reordering), letting the guest overwrite data the render thread has
  // not finished reading. Release fence before publishing the word, the
  // same shape as the IO-completion ordering fix in work819.
  __atomic_thread_fence(__ATOMIC_RELEASE);
  if (auto *word = GuestPtr<be_u32>(completion_va))
    *word = fence;
  ++g_fences_done;
}

// Render thread only: time spent running work since the last frame ended, and
// when the running item started; of that time, how much it waited (WaitScope).
Clock::duration g_busy{};
Clock::time_point g_item_start{};
Clock::duration g_waited{};
thread_local bool t_render_thread = false;

// TW2 (2026-11-13, tw2de_repeat_draw_fast): counts the items run, so a draw can tell that nothing else ran since the
// draw before it (ItemSerial).
uint64_t g_item_serial = 0;

// TW2 (2026-11-14, tw2de_lookahead): the ring position and tag of the item RunRing is running.
uint64_t g_exec_pos = UINT64_MAX;
const void *g_exec_tag = nullptr;
// Build 621 render-wedge naming: atomic mirrors of what the render worker is
// executing, readable from the escape tick on another thread (the plain
// g_exec_pos above is render-thread-only). exec_locked: -1 nothing running,
// 0 unlocked item, 1 waiting for State().mutex, 2 holding it. exec_start_ms
// is g_item_start (batch start under batch_clock, item start otherwise) in
// steady-clock ms: no extra clock read per item, and a >4 s wedge's age is
// exact enough to name it. Published by Execute (work1032b shadow below).
std::atomic<uint64_t> g_exec_pos_atomic{UINT64_MAX};
std::atomic<int64_t> g_exec_start_ms{0};
std::atomic<int> g_exec_locked{-1};
// work1032b: the mirrors above are a watchdog heartbeat, read only by
// the escape tick (seconds cadence, wedge/state lines), yet Execute
// paid 9-10 relaxed atomic loads/stores per item (~1,500-1,800
// items/fr: the queue-notify and batch-clock comments above) to
// publish and then restore them, plus a duration_cast per item.
// The render thread is the only writer, so it keeps a plain shadow
// of what it last published and stores only fields that changed;
// there is no per-item restore (the next item overwrites, and going
// to sleep publishes idle once, below). A nested Execute (an item
// run inline from inside another) does not publish at all: the
// outer item is what occupies the thread, so its name is the honest
// wedge name. Reader-visible values while an item runs are the
// same as before; between items exec_locked now holds the last
// item's state until the sleep publish or the next item, where the
// restore used to put -1 back -- the waiting flag beside it in both
// reader lines is what separates asleep from busy, and the escape
// gate itself never read these mirrors.
uint64_t g_exec_shadow_pos = UINT64_MAX;
Clock::time_point g_exec_shadow_start{};
int g_exec_shadow_locked = -1;
int g_exec_depth = 0;  // render thread only, like the shadows
inline void PublishExecLocked(int locked) {
  if (g_exec_shadow_locked != locked) {
    g_exec_shadow_locked = locked;
    g_exec_locked.store(locked, std::memory_order_relaxed);
  }
}
// Going to sleep: one idle publish per sleep, not per item.
inline void PublishExecIdle() {
  if (g_exec_shadow_pos != UINT64_MAX) {
    g_exec_shadow_pos = UINT64_MAX;
    g_exec_pos_atomic.store(UINT64_MAX, std::memory_order_relaxed);
  }
  PublishExecLocked(-1);
}
inline const void *ItemTag(const Item &item) {
  return item.tag_offset == kNoTag ? nullptr : static_cast<const char *>(item.prefetch[0]) + item.tag_offset;
}

void Execute(Item &item) {
  ++g_item_serial;
  // Build 621: publish the wedge mirrors (render thread only; an inline
  // Execute on a guest thread during shutdown must not overwrite them).
  const bool publish = t_render_thread && g_exec_depth == 0;
  if (t_render_thread)
    ++g_exec_depth;
  if (publish) {
    if (g_exec_shadow_pos != g_exec_pos) {
      g_exec_shadow_pos = g_exec_pos;
      g_exec_pos_atomic.store(g_exec_pos, std::memory_order_relaxed);
    }
    // Under batch_clock a whole batch shares g_item_start, so the
    // cast (a divide) runs once per batch, not once per item.
    if (g_exec_shadow_start != g_item_start) {
      g_exec_shadow_start = g_item_start;
      g_exec_start_ms.store(
          std::chrono::duration_cast<std::chrono::milliseconds>(g_item_start.time_since_epoch()).count(),
          std::memory_order_relaxed);
    }
    PublishExecLocked(item.locked ? 1 : 0);
  }
  if (item.locked) {
    // tw2de (2026-11-05, [rtwork]): the wait for State().mutex (a game thread's hook holding it) timed.
    std::unique_lock lock(State().mutex, std::defer_lock);
    if (rtw::On()) {
      const rtw::Scope wait(rtw::kLockWait);
      lock.lock();
    } else {
      lock.lock();
    }
    if (publish)
      PublishExecLocked(2);
    item.work();
  } else {
    item.work();
  }
  if (t_render_thread)
    --g_exec_depth;
  // work1032b: no restore publish; the next item (or the sleep
  // publish) overwrites the mirrors. See the shadow comment above.
}

// TW2 (2026-11-12, port 105, tw2de_renut_lockfree_queue): Run with the ring. The items are taken in order as long as
// they are published, at most kRingRun before the done bookkeeping; with none ready the thread does its idle work
// (RequestIdleWork), then says it is going to sleep (g_waiting), looks once more, and sleeps in g_work_cv under g_mutex:
// a push that read g_waiting false after publishing (both sides store, then load, sequentially consistent) is seen by
// that last look, and one that read it true takes g_mutex before it notifies, so it cannot notify between the look and
// the wait.
constexpr size_t kRingRun = 256;
void RunRing() {
  static const bool batch_clock = REXCVAR_GET(tw2de_renut_batch_clock);
  static const bool prefetch = REXCVAR_GET(tw2de_renut_prefetch_next);
  uint64_t pos = g_dequeue.load(std::memory_order_relaxed);
  for (;;) {
    if (!RingReady(pos)) {
      // tw2de (2026-10-28): idle work while nothing is queued, a part at a time.
      while (!RingReady(pos) && g_idle_work.load(std::memory_order_seq_cst) &&
             g_accepting.load(std::memory_order_relaxed)) {
        if (!StepDeferredMemExportsIdle())
          g_idle_work.store(false, std::memory_order_relaxed);
      }
    }
    if (!RingReady(pos)) {
      PublishExecIdle();  // work1032b: wedge mirrors read idle while asleep
      g_waiting.store(true, std::memory_order_seq_cst);
      bool stopping = false;
      if (!RingReadySc(pos)) {
        std::unique_lock lock(g_mutex);
        g_render_waiting = true;
        if (g_wake_batch > 1) {
          // draws queued without a wake are taken within 2 ms at the latest.
          // work898: idle work also ends the wait (RequestIdleWork wakes a
          // sleeper; without this the wake was lost and a deferred
          // memexport completion sat until the next queued item).
          while (!RingReady(pos) && !g_stopping &&
                 !g_idle_work.load(std::memory_order_seq_cst))
            g_work_cv.wait_for(lock, std::chrono::milliseconds(2));
        } else {
          g_work_cv.wait(lock, [pos] {
            return RingReady(pos) || g_stopping ||
                   g_idle_work.load(std::memory_order_seq_cst);
          });
        }
        g_render_waiting = false;
        stopping = g_stopping;
      }
      g_waiting.store(false, std::memory_order_relaxed);
      if (!RingReady(pos)) {
        if (stopping) {
          // work898: exit only once no pusher can still publish (see
          // g_pushers_inflight). A claimed-but-unpublished position keeps
          // enqueue > pos; a pusher before its claim keeps the count > 0.
          if (!g_accepting.load(std::memory_order_seq_cst) &&
              g_pushers_inflight.load(std::memory_order_seq_cst) == 0 &&
              g_enqueue.load(std::memory_order_acquire) == pos)
            break;
          std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        continue;
      }
    }
    const Clock::time_point start = Clock::now();
    if (batch_clock)
      g_item_start = start;
    size_t n = 0;
    Clock::time_point item_start = start;
    do {
      RingSlot &slot = g_ring[pos & (kRingSlots - 1)];
      if (prefetch && RingReady(pos + 1))
        PrefetchItem(g_ring[(pos + 1) & (kRingSlots - 1)].item);
      if (!batch_clock)
        g_item_start = item_start;
      g_exec_pos = pos;  // TW2 (2026-11-14, tw2de_lookahead)
      g_exec_tag = ItemTag(slot.item);
      Execute(slot.item);
      g_exec_tag = nullptr;
      g_exec_pos = UINT64_MAX;
      slot.item.work = nullptr;  // the closure's captures go now, as the batch's cleared vector freed them
      slot.seq.store(pos + kRingSlots, std::memory_order_release);
      ++pos;
      g_dequeue.store(pos, std::memory_order_relaxed);
      ++n;
      if (!batch_clock) {
        const Clock::time_point end = Clock::now();
        g_busy += end - item_start;
        item_start = end;
      }
    } while (n < kRingRun && RingReady(pos));
    if (batch_clock)
      g_busy += Clock::now() - start;
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      g_items_done += n;
      wake = g_done_waiters > 0 || DoneNotifyAll();
    }
    if (wake)
      g_done_cv.notify_all();
  }
  {
    std::lock_guard lock(g_mutex);
    g_running = false;
  }
  g_accepting.store(false, std::memory_order_release);
  g_done_cv.notify_all();
}

void Run() {
  {
    // tw2de: the thread may be a plain pthread on the Switch (Start), so it records its own id.
    std::lock_guard lock(g_mutex);
    g_thread_id = std::this_thread::get_id();
  }
#if defined(_WIN32)
  SetThreadDescription(GetCurrentThread(), L"renut render");
#endif
  tw2de::renut_gpu::OnRenderThreadStart();  // tw2de: its core and priority on the Switch
#if defined(__SWITCH__)
  // tw2de (2026-10-24): sampled through the game thread's slow frames too (tw2de_cpu_profiler,
  // tw2de_slow_frame_profile_ms): what the render thread did while the game waited for its fences.
  os::switch_cpu_profiler::MarkSlowFrameCompanion("render");
#endif
  t_render_thread = true;
  // tw2de (2026-12-16): say that the render thread is alive and which queue it drains. Without this line a log cannot
  // tell "the queue is not being drained" from "the queue is drained and the work does nothing", and the 04:38 run
  // needs exactly that distinction: three clears and a resolve queued, presents 0.
  RGPU_INFO("[render] thread started (lock-free queue {})", LockfreeOn() ? "on" : "off");
  if (LockfreeOn()) {  // TW2 (2026-11-12, port 105, tw2de_renut_lockfree_queue)
    RunRing();
    return;
  }
  std::vector<Item> batch;
  for (;;) {
    {
      std::unique_lock lock(g_mutex);
      // tw2de (2026-10-28): idle work (RequestIdleWork) while nothing is queued, a part at a time, without g_mutex.
      while (g_queue.empty() && !g_stopping && g_idle_work.load(std::memory_order_relaxed)) {
        lock.unlock();
        const bool more = StepDeferredMemExportsIdle();
        if (!more)
          g_idle_work.store(false, std::memory_order_relaxed);
        lock.lock();
      }
      g_render_waiting = true;
      PublishExecIdle();  // work1032b: wedge mirrors read idle while asleep
      g_waiting.store(true, std::memory_order_seq_cst);  // work898: RequestIdleWork's wake check
      if (WakeBatch() > 1) {
        // tw2de (from sa2-nx) (tw2de_renut_wake_batch): draws queued without a wake are taken within 2 ms at the latest.
        while (g_queue.empty() && !g_stopping &&
               !g_idle_work.load(std::memory_order_seq_cst))
          g_work_cv.wait_for(lock, std::chrono::milliseconds(2));
      } else {
        g_work_cv.wait(lock, [] {
          return !g_queue.empty() || g_stopping ||
                 g_idle_work.load(std::memory_order_seq_cst);
        });
      }
      g_render_waiting = false;
      g_waiting.store(false, std::memory_order_relaxed);
      if (g_queue.empty()) {
        // work898: woken for idle work, not shutdown: go round again so
        // the idle loop above runs it. Breaking here would end the
        // render thread on a RequestIdleWork during sleep.
        if (!g_stopping && g_idle_work.load(std::memory_order_seq_cst))
          continue;
        break;
      }
      batch.swap(g_queue);
    }
    // tw2de (2026-10-19, render-thread proposal 19): one clock read per item (the end of one is the start of the
    // next). Its other half, one State().mutex hold across consecutive locked items, hung the emulator run at the
    // first loading screen (a game thread's hook waits on the lock while the render thread's next item waits on it):
    // each item takes the lock on its own, as before.
    Clock::time_point start = Clock::now();
    static const bool batch_clock = REXCVAR_GET(tw2de_renut_batch_clock);
    if (batch_clock) {
      // tw2de (2026-10-20, from sa2-nx): the batch's start for every item (QueueFrame's item counts its frame up to itself from
      // there and leaves the rest of the batch to the next frame), one clock read at the end.
      g_item_start = start;
      static const bool prefetch = REXCVAR_GET(tw2de_renut_prefetch_next);
      const size_t n = batch.size();
      for (size_t i = 0; i < n; ++i) {
        if (prefetch && i + 1 < n)
          PrefetchItem(batch[i + 1]);
        Execute(batch[i]);
      }
      g_busy += Clock::now() - start;
    } else {
      for (Item &item : batch) {
        g_item_start = start;
        Execute(item);
        const Clock::time_point end = Clock::now();
        g_busy += end - start;
        start = end;
      }
    }
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      g_items_done += batch.size();
      wake = g_done_waiters > 0 || DoneNotifyAll();
    }
    if (wake)
      g_done_cv.notify_all();
    batch.clear();
  }
  {
    std::lock_guard lock(g_mutex);
    g_running = false;
  }
  g_done_cv.notify_all();
}

void Start() {
  std::call_once(g_start_once, [] {
    InstallLateInput();  // tw2de (2026-10-19, tw2de_late_input): the delay function (it reads the key per frame)
    std::lock_guard lock(g_mutex);
    // work933: g_running/g_accepting are set after the thread exists
    // (below, still under g_mutex). Set before, a ring allocation or
    // thread-creation failure left them latched true with no thread
    // draining: Drain/WaitForFenceProgress/CompletionEscapeTick then
    // reported a running queue that would never move, and the retry
    // (call_once does not latch on a throw) leaked the first ring.
    // TW2 (port 105, tw2de_renut_lockfree_queue): latched before the thread is made and before g_started's release;
    // the ring, each slot free for its position.
    g_lockfree = REXCVAR_GET(tw2de_renut_lockfree_queue);
    g_notify_idle = tw2de::renut_gpu::QueueNotifyIdleOn();
    g_wake_batch = WakeBatch();
    if (LockfreeOn() && !g_ring) {  // work933: reuse a failed attempt's ring
      g_ring = new RingSlot[kRingSlots];
      for (uint64_t i = 0; i < kRingSlots; ++i)
        g_ring[i].seq.store(i, std::memory_order_relaxed);
    }
    // Never joined or destroyed: the renderer's objects are left at exit too
    // (Video::BeginShutdown), and a joinable std::thread destroyed at exit
    // would terminate the process.
    // tw2de: a 1 MB stack on the Switch (the conversions and the driver run deep on this thread), never joined
    // (tw2de_renut_tuning.h); Run records its id.
    // work969: StartLongLivedThread no longer throws; this thread is
    // essential, so fail the call_once attempt (retryable, g_running
    // still false) instead of latching a queue nobody drains.
    if (!tw2de::renut_gpu::StartLongLivedThread(Run, 1024 * 1024))
      throw std::runtime_error("render thread creation failed");
    // work933: only now does the queue take work. Run's first steps are
    // gated on g_mutex (its id) or re-check these flags in its wait
    // predicates, and no push can pass Start's call_once meanwhile, so
    // setting them after creation (still under g_mutex) loses no wake.
    g_running = true;
    if (LockfreeOn())
      g_accepting.store(true, std::memory_order_release);
    if (REXCVAR_GET(log_diagnostics)) RGPU_INFO("Render thread started{}", LockfreeOn() ? " (lock-free queue)" : "");
  });
  // TW2 (port 105): release, read with acquire by Push: the ring's latch and the ring itself are seen with it.
  g_started.store(true, std::memory_order_release);
}

// tw2de (2026-10-20, from sa2-nx, tw2de_renut_wake_batch): before a thread waits for the render thread, the draws queued without a
// wake are handed over. Requires g_mutex.
void WakeForWaitLocked() {
  if (LockfreeOn()) {  // TW2 (port 105, tw2de_renut_lockfree_queue)
    if (g_render_waiting && g_ring && RingReady(g_dequeue.load(std::memory_order_relaxed)))
      g_work_cv.notify_one();
    return;
  }
  if (g_render_waiting && !g_queue.empty())
    g_work_cv.notify_one();
}

// TW2 (2026-11-12, port 105, tw2de_renut_lockfree_queue): Push with the ring; false when the item was not queued (the
// ring is full and this is the render thread, which cannot wait for itself). A non-draw item, or g_wake_batch draws not
// yet taken, wakes a render thread that is going to sleep (RunRing says why no wake is lost).
bool PushRing(Item &&item, bool draw) {
  uint64_t pos = g_enqueue.load(std::memory_order_relaxed);
  RingSlot *slot;
  for (;;) {
    slot = &g_ring[pos & (kRingSlots - 1)];
    const uint64_t seq = slot->seq.load(std::memory_order_acquire);
    const int64_t diff = int64_t(seq - pos);
    if (diff == 0) {
      if (g_enqueue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
        break;
    } else if (diff < 0) {
      // Full: the render thread is kRingSlots items behind.
      if (t_render_thread) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
          RGPU_WARN("Render thread queue full ({} items): the render thread's own item ran at once "
                    "(tw2de_renut_lockfree_queue)", kRingSlots);
        return false;
      }
      if (g_waiting.load(std::memory_order_seq_cst)) {  // (a signal is a kernel call on the Switch: only to a sleeper)
        {
          std::lock_guard lock(g_mutex);
        }
        g_work_cv.notify_one();
      }
      std::this_thread::yield();
      pos = g_enqueue.load(std::memory_order_relaxed);
    } else {
      pos = g_enqueue.load(std::memory_order_relaxed);
    }
  }
  __builtin_prefetch(&g_ring[(pos + kRingAhead) & (kRingSlots - 1)], 1);
  slot->item = std::move(item);
  // Published, then g_waiting read: a sequentially consistent store and load (stlr, ldar), RunRing's order.
  slot->seq.store(pos + 1, std::memory_order_seq_cst);
  const bool wake = (g_waiting.load(std::memory_order_seq_cst) &&
                     (!draw || pos + 1 - g_dequeue.load(std::memory_order_relaxed) >= g_wake_batch)) ||
                    !g_notify_idle;
  if (wake) {
    {
      std::lock_guard lock(g_mutex);
    }
    g_work_cv.notify_one();
  }
  return true;
}

void Push(std::function<void()> work, bool locked, const void *prefetch0 = nullptr,
          const void *prefetch1 = nullptr, bool draw = false, int32_t tag_offset = kNoTag) {
  if (!g_started.load(std::memory_order_acquire)) [[unlikely]]
    Start();
  if (LockfreeOn()) {  // TW2 (port 105, tw2de_renut_lockfree_queue)
    Item item{std::move(work), locked, tag_offset, {prefetch0, prefetch1}};
    // work898: counted across the accepting check + claim/publish so the
    // render thread cannot exit between them (see g_pushers_inflight).
    g_pushers_inflight.fetch_add(1, std::memory_order_seq_cst);
    const bool queued =
        g_accepting.load(std::memory_order_seq_cst) && PushRing(std::move(item), draw);
    g_pushers_inflight.fetch_sub(1, std::memory_order_seq_cst);
    if (queued)
      return;
    // Stopping, or the render thread's own item in a full ring: run here, as a push while stopping did.
    Execute(item);
    return;
  }
  {
    std::unique_lock lock(g_mutex);
    // (Work queued by the render thread's own work runs after it.)
    if (g_running && !g_stopping) {
      g_queue.push_back({std::move(work), locked, tag_offset, {prefetch0, prefetch1}});
      ++g_items_queued;
      // tw2de (from sa2-nx) (tw2de_renut_wake_batch): a draw wakes a sleeping render thread once enough are queued.
      const bool wake = (g_render_waiting && (!draw || g_queue.size() >= WakeBatch())) ||
                        !tw2de::renut_gpu::QueueNotifyIdleOn();
      lock.unlock();
      if (wake)
        g_work_cv.notify_one();
      return;
    }
  }
  // Shutting down: nothing takes work any more, so run it here.
  Item item{std::move(work), locked, kNoTag, {}};
  Execute(item);
}

} // namespace

void Queue(std::function<void()> work) {
  Push(std::move(work), true);
}

void QueueUnlocked(std::function<void()> work) {
  Push(std::move(work), false);
}

void QueuePrefetched(const void *prefetch0, const void *prefetch1, std::function<void()> work) {
  Push(std::move(work), true, prefetch0, prefetch1, true);  // tw2de (from sa2-nx): the game's draws (tw2de_renut_wake_batch)
}

void QueueTagged(const void *tag, const void *prefetch0, const void *prefetch1, bool draw,
                 std::function<void()> work) {
  if (!prefetch0)
    prefetch0 = tag;
  // work933: subtracting unrelated/null pointers is UB even when the
  // result is then discarded by the fits check; only subtract when
  // both ends exist (a null tag is simply untagged).
  const ptrdiff_t offset =
      tag && prefetch0 ? static_cast<const char *>(tag) - static_cast<const char *>(prefetch0) : 0;
  const bool fits = tag && prefetch0 && offset > INT32_MIN && offset <= INT32_MAX;
  Push(std::move(work), true, prefetch0, prefetch1, draw, fits ? int32_t(offset) : kNoTag);
}

const void *CurrentTag() {
  return t_render_thread ? g_exec_tag : nullptr;
}

bool PeekTag(uint64_t ahead, const void **tag) {
  if (!t_render_thread || !g_lockfree || g_exec_pos == UINT64_MAX || ahead == 0 || ahead >= kRingSlots / 2)
    return false;
  const uint64_t pos = g_exec_pos + ahead;
  if (!RingReady(pos))
    return false;
  *tag = ItemTag(g_ring[pos & (kRingSlots - 1)].item);
  return true;
}

void QueueFenceCompletion(u32 completion_va, u32 fence, uint64_t after_callback) {
  // TW2 (2026-11-14, tw2de_lookahead): tagged as touching no texture (kNoneTag), still without State().mutex.
  Push([completion_va, fence, after_callback] {
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      // Fences complete in order: behind one still waiting, this one waits too.
      if (g_pending_fences.empty() && after_callback <= g_callbacks_run)
        WriteFence(completion_va, fence);
      else
        g_pending_fences.push_back({completion_va, fence, after_callback});
      wake = g_done_waiters > 0 || DoneNotifyAll();  // tw2de (from sa2-nx)
    }
    if (wake)
      g_done_cv.notify_all();
  }, false, &lookahead::kNoneTag, nullptr, false, 0);
}

void QueueCallbackMarker(uint64_t seq) {
  {
    std::lock_guard lock(g_mutex);
    g_callbacks_queued = std::max(g_callbacks_queued, seq);
  }
  Push([seq] {
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      g_callbacks_reached = std::max(g_callbacks_reached, seq);
      ++g_fences_done;  // wakes WaitForFenceProgress: there is a callback to run
      wake = g_done_waiters > 0 || DoneNotifyAll();  // tw2de (from sa2-nx)
    }
    if (wake)
      g_done_cv.notify_all();
  }, false, &lookahead::kNoneTag, nullptr, false, 0);
}

uint64_t CallbacksReached() {
  std::lock_guard lock(g_mutex);
  return g_callbacks_reached;
}

void CallbacksRun(uint64_t seq) {
  bool wake;
  {
    std::lock_guard lock(g_mutex);
    g_callbacks_run = std::max(g_callbacks_run, seq);
    size_t written = 0;
    for (; written < g_pending_fences.size(); ++written) {
      const PendingFence &p = g_pending_fences[written];
      if (p.after_callback > g_callbacks_run)
        break;
      WriteFence(p.completion_va, p.fence);
    }
    g_pending_fences.erase(g_pending_fences.begin(), g_pending_fences.begin() + written);
    wake = g_done_waiters > 0 || DoneNotifyAll();  // tw2de (from sa2-nx)
  }
  if (wake)
    g_done_cv.notify_all();
}

// 595 (audit B): the gated completion escape. Shape it answers (583-594, four
// runs): transition burst, then presents/draws stop, main + phase threads park
// on semaphores nobody releases, workers idle, guest render thread spins in
// D3D instead of presenting; 583 measured callbacks reached 0 / run 0 with
// 1052 items queued. Fence completions are gated on callback *run*, and
// callbacks run only when a guest hook calls RunReadyCallbacks after the
// marker is reached - if the marker sits behind a present item that itself
// waits on guest progress, the guest fence word is never written and the spin
// is forever. Escape: dequeue unmoved >= 4 s AND (unreached callback OR
// pending fences) -> force-reach queued markers, write pending fences whose
// after_callback <= forced reach, wake fence waiters, log loudly via PortLog.
// The guest callback itself is NOT run here (wrong thread); it runs at the
// next RunReadyCallbacks, and CallbacksRun then finds its fences already
// written. No synthesised semaphore releases, no movie force-finish. Repeat
// escapes need another >= 4 s of stuck dequeue, capped, each logged: if this
// fires in a healthy phase the log says so plainly.
bool CompletionEscapeTick() {
  static std::mutex escape_mutex;
  std::lock_guard escape_lock(escape_mutex);
  static uint64_t last_dequeue = UINT64_MAX;
  static uint64_t last_enqueue = UINT64_MAX;
  static Clock::time_point progress_since = Clock::now();
  static Clock::time_point last_escape{};
  static Clock::time_point last_state_log{};
  static unsigned escapes = 0;
  static bool wedge_logged = false;  // build 621: [render-wedge] once per stuck episode
  const Clock::time_point now = Clock::now();
  std::string state;
  std::string state_line;
  std::string wedge_line;
  bool fired = false;
  bool wake = false;
  {
    std::lock_guard lock(g_mutex);
    const uint64_t dequeue = LockfreeOn() ? g_dequeue.load(std::memory_order_relaxed) : g_items_done;
    const uint64_t enqueue = LockfreeOn() ? g_enqueue.load(std::memory_order_relaxed) : g_items_queued;
    // 597: progress is dequeue OR enqueue moving. 596's gate watched dequeue
    // alone and left no state line, so "gate unmet" vs "never evaluated" vs
    // "dequeue kept moving" was guesswork across ~40 s of freeze. Enqueue
    // moving means the guest is still feeding the queue (loading / shader
    // compile), which must never trigger a forced completion.
    if (dequeue != last_dequeue || enqueue != last_enqueue) {
      last_dequeue = dequeue;
      last_enqueue = enqueue;
      progress_since = now;
      wedge_logged = false;  // build 621: progress ends the stuck episode
    }
    const long long stuck_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - progress_since).count();
    const bool unreached = g_callbacks_queued > g_callbacks_reached;
    // 597 (596 audit defect 2): reached-but-never-run was invisible and
    // unescaped. If markers were reached but no guest thread runs the
    // callbacks (the render guest thread spins upstream of its next D3D
    // call), fences gated on them pend forever and the old gate -- which
    // also required pending fences -- could stay inert when the debt was
    // the unrun callback itself.
    const bool unrun = g_callbacks_reached > g_callbacks_run;
    const bool pending = !g_pending_fences.empty();
    const bool pending_beyond_queued =
        pending && g_pending_fences.front().after_callback > g_callbacks_queued;
    const char *gate = "moving";
    bool fire = false;
    bool write_all_fences = false;
    if (!g_running || g_stopping) {
      gate = "render-thread-not-running";
    } else if (stuck_ms < 4000) {
      gate = "stuck<4s";
    } else if (!unreached && !unrun && !pending) {
      // The 596 shape as logged: no completion debt exists on this side, so
      // there is nothing safe to force. The state line below proves it
      // every 5 s instead of leaving silence.
      gate = "no-completion-debt";
    } else if (escapes >= 64) {
      gate = "escape-cap";
    } else if (last_escape != Clock::time_point{} &&
               std::chrono::duration_cast<std::chrono::milliseconds>(now - last_escape).count() < 4000) {
      gate = "cooldown";
    } else if (pending_beyond_queued && !unreached && !unrun && stuck_ms < 8000) {
      // A fence gated on a callback seq beyond every queued marker: that
      // marker is not coming through this queue. Give it a longer stuck
      // window (8 s, enqueue also frozen) before writing past it.
      gate = "pending-beyond-queued<8s";
    } else {
      fire = true;
      write_all_fences = pending_beyond_queued;
      gate = write_all_fences ? "FIRE-write-all-fences" : "FIRE";
    }
    if (fire) {
      const uint64_t forced_reach = std::max(g_callbacks_reached, g_callbacks_queued);
      g_callbacks_reached = forced_reach;
      ++g_fences_done;  // wakes WaitForFenceProgress: there is a callback to run
      size_t written = 0;
      for (; written < g_pending_fences.size(); ++written) {
        const PendingFence &p = g_pending_fences[written];
        if (!write_all_fences && p.after_callback > forced_reach)
          break;
        WriteFence(p.completion_va, p.fence);
      }
      g_pending_fences.erase(g_pending_fences.begin(), g_pending_fences.begin() + written);
      wake = g_done_waiters > 0 || DoneNotifyAll();
      ++escapes;
      last_escape = now;
      progress_since = now;  // a repeat needs a fresh stuck period
      fired = true;
      state = fmt::format("dequeue+enqueue stuck {} ms, callbacks queued {} reached {} run {}, {} fence(s) written "
                          "by escape{}, {} still pending",
                          stuck_ms, g_callbacks_queued, g_callbacks_reached, g_callbacks_run, written,
                          write_all_fences ? " (past a never-queued callback)" : "", g_pending_fences.size());
    }
    // Build 621 wedge naming (log-only; the gate above is unchanged -- with
    // no completion debt there is still nothing safe to force). What 620's
    // log could not say: is the worker busy inside an item (exec_age large,
    // waiting 0), asleep with work ready (waiting 1, exec_locked -1), or
    // blocked taking State().mutex (exec_locked 1)? Plus plume's current
    // driver call, which separates a Turnip pipeline-compile hang from a
    // submit/present/fence hang.
    const int exec_locked = g_exec_locked.load(std::memory_order_relaxed);
    const uint64_t exec_pos = g_exec_pos_atomic.load(std::memory_order_relaxed);
    const int64_t exec_start_ms = g_exec_start_ms.load(std::memory_order_relaxed);
    const long long now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const long long exec_age_ms =
        exec_locked >= 0 && exec_start_ms > 0 ? std::max<long long>(0, now_ms - exec_start_ms) : 0;
    const int waiting = (g_render_waiting || g_waiting.load(std::memory_order_relaxed)) ? 1 : 0;
    const char *plume_stage = TW2_PlumeStageName ? TW2_PlumeStageName() : "unavailable";
    const long long plume_age_ms = TW2_PlumeStageAgeMs ? TW2_PlumeStageAgeMs() : 0;
    if (stuck_ms >= 4000 && !wedge_logged && std::string(gate) == "no-completion-debt") {
      wedge_logged = true;
      // Build 624: queued 0 + worker waiting means the guest stopped
      // feeding the queue (623's guest garbage traversal), the opposite
      // of 620's backed-up render wedge. Name the shape honestly so the
      // log line is never quoted as a host render hang.
      const long long queued_now = enqueue >= dequeue ? (long long)(enqueue - dequeue) : 0;
      const char *shape = queued_now == 0 && waiting ? "[guest-starved]" : "[render-wedge]";
      wedge_line = fmt::format(
          "{} dequeue {} enqueue {} queued {} stuck_ms {} frames {}/{} waiting {} "
          "exec_pos {} exec_age_ms {} exec_locked {} plume_stage {} plume_age_ms {} gate {}",
          shape, dequeue, enqueue, queued_now, stuck_ms, g_frames_queued,
          g_frames_done, waiting,
          exec_pos == UINT64_MAX ? -1LL : (long long)exec_pos, exec_age_ms, exec_locked, plume_stage,
          plume_age_ms, gate);
    }
    // 597: periodic escape-state line (at most 1 per 5 s, from the ticker /
    // QueueFrame stall slices that already call this). Healthy phase proof
    // and freeze diagnosis in one grep: [escape-state].
    if (last_state_log == Clock::time_point{} ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_state_log).count() >= 5000) {
      last_state_log = now;
      state_line = fmt::format(
          "[escape-state] running {} stopping {} lockfree {} dequeue {} enqueue {} queued {} stuck_ms {} "
          "frames {}/{} cb queued/reached/run {}/{}/{} pending_fences {} first_fence {:#x} after_cb {} escapes {} "
          "gate {} waiting {} exec_pos {} exec_age_ms {} exec_locked {} plume_stage {} plume_age_ms {}",
          g_running ? 1 : 0, g_stopping ? 1 : 0, LockfreeOn() ? 1 : 0, dequeue, enqueue,
          enqueue >= dequeue ? enqueue - dequeue : 0, stuck_ms, g_frames_queued, g_frames_done,
          g_callbacks_queued, g_callbacks_reached, g_callbacks_run, g_pending_fences.size(),
          pending ? g_pending_fences.front().fence : 0,
          pending ? g_pending_fences.front().after_callback : 0, escapes, gate, waiting,
          exec_pos == UINT64_MAX ? -1LL : (long long)exec_pos, exec_age_ms, exec_locked, plume_stage,
          plume_age_ms);
    }
  }
  if (wake)
    g_done_cv.notify_all();
  if (!wedge_line.empty())
    TW2_PortLog(wedge_line.c_str());
  if (!state_line.empty())
    TW2_PortLog(state_line.c_str());
  if (fired)
    TW2_PortLog(fmt::format("[fence] COMPLETION ESCAPE #{}: {}", escapes, state).c_str());
  return fired;
}

// tw2de (2026-12-16): the same line for a caller that already holds g_mutex (the Swap's timed wait below).
namespace {
std::string DescribeForFenceWaitLocked(FenceWaitState *state = nullptr) {
  // TW2 (port 105): with the ring, the items queued are its claimed positions not yet taken.
  const size_t queued = LockfreeOn() ? size_t(g_enqueue.load(std::memory_order_acquire) -
                                              g_dequeue.load(std::memory_order_relaxed))
                                     : g_queue.size();
  const uint64_t queued_all = LockfreeOn() ? g_enqueue.load(std::memory_order_acquire) : g_items_queued;
  if (state)
    *state = {g_render_waiting, queued, g_pending_fences.size()};
  return fmt::format("render thread {}, {} items queued ({} queued and {} done in all), frames {} queued / {} done, "
                     "fences done {}, callbacks reached {} / run {}, {} fence completions waiting for a callback{}",
                     g_render_waiting ? "idle (waiting for work)" : "busy", queued, queued_all,
                     g_items_done, g_frames_queued, g_frames_done, g_fences_done, g_callbacks_reached,
                     g_callbacks_run, g_pending_fences.size(),
                     g_pending_fences.empty()
                         ? std::string()
                         : fmt::format(" (the first {:#x} after callback {})", g_pending_fences.front().fence,
                                       g_pending_fences.front().after_callback));
}
}  // namespace

// tw2de (2026-10-24, the slow frames' fence waits): the render thread's side of a long fence wait, for the log.
std::string DescribeForFenceWait(FenceWaitState *state) {
  std::lock_guard lock(g_mutex);
  return DescribeForFenceWaitLocked(state);
}

bool WaitForFenceProgress(std::chrono::milliseconds timeout) {
  std::unique_lock lock(g_mutex);
  if (!g_running || g_stopping)
    return false;
  const uint64_t seen = g_fences_done;
  WakeForWaitLocked();  // tw2de (from sa2-nx) (tw2de_renut_wake_batch)
  ++g_done_waiters;  // tw2de (from sa2-nx) (tw2de_renut_done_notify_waiters)
  g_done_cv.wait_for(lock, timeout,
                     [seen] { return g_fences_done != seen || !g_running || g_stopping; });
  --g_done_waiters;
  return g_running && !g_stopping;
}

// tw2de (2026-10-19, input latency, tw2de_late_input): the game reads its controller at the start of a frame, and
// when the render thread is the slower of the two its frame then waits: the Swap below waits for the frame before to be
// done. The slack of a frame is that wait plus the delay its read already had: how much later the read could have been
// without the frame reaching the render thread any later. The next frame's first read is delayed by the least slack of
// the last kSlackFrames frames less kLateInputMarginUs (rex::latency::SetFrameReadDelayFunction): a frame whose game
// work runs long eats into the margin, and a run of them shrinks the delay; with the game thread or the frame cap the
// limit there is no wait, and the delay goes to 0.
namespace {
constexpr uint32_t kSlackFrames = 16;
constexpr uint64_t kLateInputMarginUs = 2000;
// tw2de (2026-10-19, latency batch 3): the most the read is delayed: 80 % of the game's frame interval (averaged over
// the frames at QueueFrame), at most kLateInputCeilingUs. A fixed 30 ms held it back where the GPU is the limit: the
// console's 18 fps scenes (package 35) delayed 30.0 ms with more slack than that.
constexpr uint64_t kLateInputCeilingUs = 60000;
std::atomic<uint64_t> g_frame_interval_us{0};
uint64_t g_last_queue_us = 0;
uint64_t g_slack_us[kSlackFrames] = {};
uint32_t g_slack_next = 0;
uint32_t g_slack_count = 0;
std::atomic<uint32_t> g_applied_delay_us{0};
std::atomic<uint64_t> g_delay_total_us{0}, g_delay_frames{0};

// tw2de (2026-10-20, package 36s): tw2de_late_input_gpu (36l-36r), a second slack from the GPU queue's wait, is gone:
// on the console it gained nothing at the 30 fps cap and, in scenes just able to hold 30, its delay ratcheted up to
// 29 ms and cost about 6 fps (36q). docs/deko3d-renderer.md section 25.

uint32_t LateInputDelay() {
  if (!tw2de::renut_gpu::LateInputOn() || g_slack_count < kSlackFrames) {
    g_applied_delay_us.store(0, std::memory_order_relaxed);
    return 0;
  }
  uint64_t least = UINT64_MAX;
  for (uint64_t s : g_slack_us)
    least = std::min(least, s);
  const uint64_t interval = g_frame_interval_us.load(std::memory_order_relaxed);
  const uint64_t ceiling = std::min(kLateInputCeilingUs, interval * 4 / 5);
  const uint64_t delay = least > kLateInputMarginUs ? std::min(least - kLateInputMarginUs, ceiling) : 0;
  g_applied_delay_us.store(uint32_t(delay), std::memory_order_relaxed);
  g_delay_total_us.fetch_add(delay, std::memory_order_relaxed);
  g_delay_frames.fetch_add(1, std::memory_order_relaxed);
  return uint32_t(delay);
}
}  // namespace

void InstallLateInput() {
  rex::latency::SetFrameReadDelayFunction(&LateInputDelay);
}

std::string LateInputReport() {
  const uint64_t frames = g_delay_frames.exchange(0, std::memory_order_relaxed);
  const uint64_t total = g_delay_total_us.exchange(0, std::memory_order_relaxed);
  return frames ? fmt::format("late input: the first controller read of a frame delayed {:.1f} ms on average ({} "
                              "frames)",
                              double(total) / 1000.0 / double(frames), frames)
                : std::string("late input: no delay");
}

namespace {
// Root-fix movement (post-647): with frames_ahead=1 the guest render thread
// starts frame N+1 (and decides whether a new world scene is ready) while
// frame N is still rendering; it arrives too early, finds no new scene and
// swaps a light post/HUD frame over the stale GBuffer (647: heavy ~0.66/swap
// excl. the sustained light run, new pictures 11.4/s, pacing OFF and the
// light-swap hold both measured dead as roots). The console's flip queue
// plus present interval never let the guest run a whole frame ahead of the
// display. Once a heavy gameplay frame has been seen, Swap waits for its
// OWN frame to present (ahead 0), so the next scene check happens after the
// previous world frame is done and the main/job threads had the full render
// duration to prepare it. Menus/movies (never heavy) keep the cvar value.
// Escape tw2-frames-ahead-1.txt restores the cvar (1) exactly.
//
// Build 688 (687 log): ahead 0 did not cure the light swaps it was
// built for (gameplay cadence still heavy 207 / light 93 per 300,
// light class-hold presenting the heavy frame through 256 light
// swaps), but it does serialise guest production behind host
// record+present: heavy Swap wait 23.0-39.1 ms inside a 40.7-43.0 ms
// heavy gap, while GPU is 27-31 ms and render busy 21-30 ms. The
// guest render thread sits idle for that wait instead of issuing
// frame N+1. Default is now ahead 1 for heavy swaps too (the cvar
// value, as pre-650); the stale-light present that motivated ahead
// 0 is covered by the post-652 light class-hold + black guard +
// hold-incomplete, none of which existed in that shape at 647.
// Escape tw2-frames-ahead-0.txt restores ahead 0 for heavy swaps
// exactly; tw2-frames-ahead-1.txt still forces the cvar and wins
// over the escape.
std::atomic<bool> g_heavy_frame_seen{false};
bool FramesAheadZeroEscape() {
  static const bool escape = TW2_FlagFilePresent("tw2-frames-ahead-0.txt") &&
                             !TW2_FlagFilePresent("tw2-frames-ahead-1.txt");
  return escape;
}
}  // namespace

void NoteSwapDraws(uint64_t draws) {
  if (draws > 400 && !g_heavy_frame_seen.exchange(true, std::memory_order_acq_rel)) {
    char line[224];
    std::snprintf(line, sizeof(line),
                  "[frames-ahead] heavy gameplay frame seen (%llu draws): Swap %s "
                  "(ahead %s; escape tw2-frames-ahead-0.txt)",
                  (unsigned long long)draws,
                  FramesAheadZeroEscape() ? "waits for its own frame" : "releases guest one frame ahead",
                  FramesAheadZeroEscape() ? "0" : "1");
    TW2_PortLog(line);
  }
}

uint64_t QueueFrame(std::function<void()> work, bool light_swap,
                    uint64_t swap_ordinal, bool heavy_swap) {
  {
    std::lock_guard lock(g_mutex);
    ++g_frames_queued;
    // work1001: queue depth the guest found at Swap (log-only).
    tw2_timeline::OnQueueDepth(
        swap_ordinal, int64_t(g_frames_queued - g_frames_done));
  }
  QueueUnlocked([work = std::move(work), swap_ordinal, heavy_swap] {
    // work1001: every draw item for this frame has run; this boundary
    // closes its record interval (wall + render-thread CPU).
    tw2_timeline::OnRenderBoundary(swap_ordinal, heavy_swap,
                                   BusyMsThisFrame(), WaitedMsThisFrame());
    work();
    tw2_timeline::OnPresentItemEnd(swap_ordinal);
    // The frame's work includes this item's (the present); Run adds the whole
    // item afterwards, so what is left of it counts to the next frame.
    const Clock::duration so_far = Clock::now() - g_item_start;
    const double busy_ms =
        std::chrono::duration<double, std::milli>(g_busy + so_far - g_waited).count();
    g_busy = -so_far;
    g_waited = {};
    frame_stats::OnRenderThreadFrame(busy_ms);
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      ++g_frames_done;
      wake = g_done_waiters > 0 || DoneNotifyAll();  // tw2de (from sa2-nx)
    }
    if (wake)
      g_done_cv.notify_all();
  });
  const auto waiting = std::chrono::steady_clock::now();
  std::unique_lock lock(g_mutex);
  WakeForWaitLocked();  // tw2de (from sa2-nx) (tw2de_renut_wake_batch)
  ++g_done_waiters;  // tw2de (from sa2-nx) (tw2de_renut_done_notify_waiters)
  // TW2 (2026-11-12, the ultimate base's rr6_frames_ahead): how many frames the game may queue ahead (1, as before).
  // Mandate 1231d movement (light-swap guest release): ahead 0 serialises
  // guest production behind EVERY swap, including the ~40% light post/HUD
  // swaps that carry no new world pose (673: heavy 527 / light 373 in the
  // cadence windows). The guest then starts the next frame only after the
  // light frame recorded, presented and bookkept, so the heavy/light
  // alternation pays light record+present serially in the pose period.
  // Heavy swaps keep ahead 0 exactly (the post-647 scene-decision guard);
  // a light swap releases the guest at ahead 1, bounded by the same
  // queued-done check, so backlog can never exceed one frame. Queue order
  // is unchanged: the next frame's items record after the light frame's.
  // Escape tw2-no-light-release.txt restores ahead 0 for light swaps too.
  static const bool no_light_release = TW2_FlagFilePresent("tw2-no-light-release.txt");
  const bool light_release = light_swap && !no_light_release &&
                             g_heavy_frame_seen.load(std::memory_order_acquire);
  const auto ready = [light_release] {
    static const uint64_t cvar_ahead = uint64_t(std::max(0, int(REXCVAR_GET(tw2de_frames_ahead))));
    static const bool escape = TW2_FlagFilePresent("tw2-frames-ahead-1.txt");
    // Build 688: heavy swaps default to ahead 1 (see NoteSwapDraws);
    // only the tw2-frames-ahead-0.txt escape serialises them again.
    const uint64_t ahead = (escape || !g_heavy_frame_seen.load(std::memory_order_acquire) ||
                            !FramesAheadZeroEscape())
                               ? cvar_ahead
                               : (light_release ? 1 : 0);
    return !g_running || g_stopping || g_frames_queued - g_frames_done <= ahead;
  };
  // tw2de (2026-12-16, the three-frame stop): this wait had no timeout, so a render thread that stopped presenting
  // left the game thread blocked in the Swap forever and said nothing in the log - which is what the 18:0x run looks
  // like from the outside (draws 61, presents 3, then nothing moves). Wait in slices and, once per stall, print what
  // the render thread is doing, so the next log names the wait instead of the port having to guess at it.
  for (uint32_t slice = 0; !g_done_cv.wait_for(lock, std::chrono::seconds(2), ready); ++slice) {
    // 586 completion-drain guarantee: while the game thread is parked in
    // Swap, re-wake the render thread every slice so queued fence
    // completions/callback markers can never sit behind a lost wakeup
    // (583 post-loading freeze: 1052 items queued, callbacks 0/0).
    WakeForWaitLocked();
    // 595: a game thread parked in Swap is also a periodic caller for the
    // gated completion escape (the ticker is the other). Dequeue-stuck gate
    // inside, so this is inert while the queue moves.
    lock.unlock();
    CompletionEscapeTick();
    lock.lock();
    if (ready())
      break;
    // [stall] decisive line: first at 4 s, then every 10 s, capped.
    // Queue drained but guest still parked => guest job producer;
    // queue stuck => render item/fence. One run separates them.
    if (slice != 1 && slice % 5 != 1)  // 590: no slice cap; a long freeze must not go silent
      continue;  // the first slice is an ordinary long frame
    const std::string state = DescribeForFenceWaitLocked();
    const uint64_t stalled_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - waiting)
                                            .count());
    lock.unlock();
    TW2_PortLog(fmt::format("[stall] [swap] game thread waiting {} ms for the render thread to finish a frame: {}",
                            stalled_ms, state)
                    .c_str());
    lock.lock();
  }
  --g_done_waiters;
  const uint64_t done = g_frames_done;
  lock.unlock();
  if (light_release) {
    // Engagement + price of the wait that remains, one line per 300 light
    // releases (guest Swap thread only, statics need no lock). wait_ms is
    // this light swap's QueueFrame wait; under ahead 0 it also included
    // the light frame's own record+present tail.
    static uint64_t releases = 0;
    static double wait_ms_total = 0;
    ++releases;
    wait_ms_total +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waiting)
            .count();
    if (releases == 1 || releases % 300 == 0) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "[light-release] %llu light swaps released ahead 1, avg QueueFrame wait "
                    "%.2f ms (escape tw2-no-light-release.txt)",
                    (unsigned long long)releases,
                    wait_ms_total / double(releases % 300 == 0 ? 300 : releases));
      TW2_PortLog(line);
      if (releases % 300 == 0)
        wait_ms_total = 0;
    }
  }
  // Build 639 (movement pacing): even the guest's frame starts. Gameplay
  // production alternates short/long frames; the guest integrates movement
  // with the real dt between its frame starts, so uneven starts are uneven
  // Geralt steps (repeat-then-step, no A-B-A). When the guest had to wait
  // here it is render-bound and has slack: hold its release to a metronome
  // at the measured average period, spending at most the slack the previous
  // frame proved, so no fps is traded for evenness.
  // Build 644 retune: 642's device log showed holds avg 5.9-8.5 ms, max
  // hitting the old 12 ms cap, on 4-12% of gameplay frames, while the
  // video's new-picture rate fell to 12.2/s (628: 16.0/s, duplicates
  // 69.4% vs 51.0%). Large holds bunch guest frame starts after long
  // render frames instead of evening them, so the harmful tail is cut:
  // at most 4 ms and at most a quarter of the proved slack. Small
  // corrections stay; escape tw2-no-frame-pacing.txt unchanged.
  // Guest-bound frames (no wait) are never held. The band (36-55 ms EMA)
  // keeps menus/movies (~30-33 ms) and loading spikes out. Escape
  // tw2-no-frame-pacing.txt. One guest thread calls Swap, so the statics
  // need no lock.
  // work1009b guest pacing limiter v2 (held design, opt-in default OFF):
  // interval-2/budget30 lineage, corrected. The shipped budget30 shared
  // last_release/period EMA/prev_slack with the all-swap metronome, so its
  // heavy grid was anchored to the previous swap (often light), its EMA
  // was swap interval not pose period, and its slack budget was the
  // previous (light) swap's wait. It also logged the intended hold, not
  // the measured sleep, and the hold itself was counted in `waited`
  // below, feeding artificial slack into late-input (double delay).
  // v2 keeps its own heavy-pose state: grid period = max(33.333 ms,
  // pose EMA) -- the interval-2 floor once the pipeline is under budget,
  // a pose metronome above it -- armed only after 32 heavy poses with
  // EMA 27-50 ms, only when this heavy swap actually waited (render-
  // bound proof), hold capped at 2.0 ms under budget / 1.5 ms above it
  // and at a quarter of THIS swap's proved wait. Late releases re-anchor
  // the grid; there is no catch-up debt. Light swaps never touch the
  // state (capping them caps guest frame starts, work735). The census
  // is log-only default ON (escape tw2-no-budget30-census.txt) and
  // reports would-hold so a future build prices arming without enabling
  // the hold; the hold itself needs tw2-budget30.txt, escape
  // tw2-no-budget30.txt wins, and budget30 suppresses the legacy
  // metronome below so the two never stack. One guest thread calls
  // Swap, so the statics need no lock.
  const auto release_ready = std::chrono::steady_clock::now();
  const double release_waited_ms =
      std::chrono::duration<double, std::milli>(release_ready - waiting).count();
  static const bool budget30_on = TW2_FlagFilePresent("tw2-budget30.txt") &&
                                  !TW2_FlagFilePresent("tw2-no-budget30.txt");
  if (!light_swap) {
    static const bool budget30_census_on =
        !TW2_FlagFilePresent("tw2-no-budget30-census.txt");
    if (budget30_on || budget30_census_on) {
      static std::chrono::steady_clock::time_point last_heavy_release{};
      static double pose_ema_ms = 0.0;
      static uint64_t warm_poses = 0, window_heavy = 0, window_inband = 0,
                      window_early = 0, window_would = 0, window_holds = 0;
      static double window_would_ms = 0.0, window_waited_ms = 0.0,
                    window_actual_ms = 0.0, window_actual_max_ms = 0.0,
                    window_overshoot_ms = 0.0, window_overshoot_max_ms = 0.0;
      static bool announced = false;
      if (!announced) {
        announced = true;
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[budget30] limiter %s census %s (opt-in tw2-budget30.txt, "
                      "escapes tw2-no-budget30.txt tw2-no-budget30-census.txt)",
                      budget30_on ? "on" : "off", budget30_census_on ? "on" : "off");
        TW2_PortLog(line);
      }
      const bool have_prev = last_heavy_release != std::chrono::steady_clock::time_point{};
      if (have_prev) {
        const double interval_ms =
            std::chrono::duration<double, std::milli>(release_ready - last_heavy_release)
                .count();
        if (interval_ms > 10.0 && interval_ms < 80.0) {
          pose_ema_ms = pose_ema_ms ? pose_ema_ms + (interval_ms - pose_ema_ms) / 16.0
                                    : interval_ms;
          ++warm_poses;
        } else {
          // Loading/menu transition or hitch: re-warm, never hold on a
          // stale EMA.
          pose_ema_ms = 0.0;
          warm_poses = 0;
        }
      }
      const bool inband = warm_poses >= 32 && pose_ema_ms >= 27.0 && pose_ema_ms <= 50.0;
      double would_ms = 0.0;
      if (inband && have_prev) {
        const bool under_budget = pose_ema_ms <= 34.5;
        const double grid_ms = std::max(100.0 / 3.0, pose_ema_ms);
        const double want_ms = grid_ms - std::chrono::duration<double, std::milli>(
                                             release_ready - last_heavy_release)
                                             .count();
        if (want_ms > 0.5)
          ++window_early;
        if (want_ms > 0.5 && release_waited_ms > (under_budget ? 0.5 : 2.0)) {
          would_ms = std::min({want_ms, under_budget ? 2.0 : 1.5,
                               release_waited_ms * 0.25});
          if (would_ms <= 0.5)
            would_ms = 0.0;
        }
      }
      ++window_heavy;
      if (inband)
        ++window_inband;
      window_waited_ms += release_waited_ms;
      if (would_ms > 0.0) {
        ++window_would;
        window_would_ms += would_ms;
        if (budget30_on) {
          const auto hold_start = std::chrono::steady_clock::now();
          std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(would_ms));
          const double actual_ms = std::chrono::duration<double, std::milli>(
                                       std::chrono::steady_clock::now() - hold_start)
                                       .count();
          const double overshoot_ms = std::max(0.0, actual_ms - would_ms);
          ++window_holds;
          window_actual_ms += actual_ms;
          window_actual_max_ms = std::max(window_actual_max_ms, actual_ms);
          window_overshoot_ms += overshoot_ms;
          window_overshoot_max_ms = std::max(window_overshoot_max_ms, overshoot_ms);
        }
      }
      last_heavy_release = std::chrono::steady_clock::now();
      if (window_heavy >= 300) {
        if (budget30_census_on) {
          char line[384];
          std::snprintf(
              line, sizeof(line),
              "[budget30-census] heavy %llu pose ema %.1f inband %llu early %llu "
              "would %llu avg %.2f waited avg %.1f on %d holds %llu actual avg %.2f "
              "max %.2f overshoot avg %.2f max %.2f (opt-in tw2-budget30.txt)",
              static_cast<unsigned long long>(window_heavy), pose_ema_ms,
              static_cast<unsigned long long>(window_inband),
              static_cast<unsigned long long>(window_early),
              static_cast<unsigned long long>(window_would),
              window_would ? window_would_ms / double(window_would) : 0.0,
              window_waited_ms / double(window_heavy), budget30_on ? 1 : 0,
              static_cast<unsigned long long>(window_holds),
              window_holds ? window_actual_ms / double(window_holds) : 0.0,
              window_actual_max_ms,
              window_holds ? window_overshoot_ms / double(window_holds) : 0.0,
              window_overshoot_max_ms);
          TW2_PortLog(line);
        }
        window_heavy = window_inband = window_early = window_would = window_holds = 0;
        window_would_ms = window_waited_ms = window_actual_ms = window_actual_max_ms =
            window_overshoot_ms = window_overshoot_max_ms = 0.0;
      }
    }
  }
  if (!budget30_on) {
    // Legacy all-swap metronome (build 639/644), unchanged except that
    // budget30 above now owns the interval-2 leg and the hold is no
    // longer counted in `waited` below. Default OFF; opt in
    // tw2-frame-pacing.txt, tw2-no-frame-pacing.txt still wins.
    static const bool pacing_on = TW2_FlagFilePresent("tw2-frame-pacing.txt") &&
                                  !TW2_FlagFilePresent("tw2-no-frame-pacing.txt");
    static std::chrono::steady_clock::time_point last_release{};
    static double period_ema_ms = 0.0, prev_slack_ms = 0.0;
    static uint64_t pace_frames = 0, pace_holds = 0;
    static double pace_hold_ms = 0.0, pace_hold_max_ms = 0.0;
    const auto now = release_ready;
    const double waited_ms = release_waited_ms;
    if (pacing_on && last_release != std::chrono::steady_clock::time_point{}) {
      const double interval_ms =
          std::chrono::duration<double, std::milli>(now - last_release).count();
      if (interval_ms > 0.0 && interval_ms < 80.0)
        period_ema_ms = period_ema_ms ? period_ema_ms + (interval_ms - period_ema_ms) / 16.0
                                       : interval_ms;
      if (period_ema_ms >= 36.0 && period_ema_ms <= 55.0 && waited_ms > 1.0) {
        const auto target = last_release + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                               std::chrono::duration<double, std::milli>(period_ema_ms));
        if (now < target) {
          const double want_ms =
              std::chrono::duration<double, std::milli>(target - now).count();
          const double hold_ms = std::min({want_ms, 4.0, prev_slack_ms * 0.25});
          if (hold_ms > 0.5) {
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(hold_ms));
            ++pace_holds;
            pace_hold_ms += hold_ms;
            pace_hold_max_ms = std::max(pace_hold_max_ms, hold_ms);
          }
        }
      }
      if (++pace_frames % 300 == 0) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[frame-pacing] period ema %.1f ms, holds %llu/300 avg %.1f max %.1f ms "
                      "(cap 4.0), guest wait %.1f ms (escape tw2-no-frame-pacing.txt)",
                      period_ema_ms, static_cast<unsigned long long>(pace_holds),
                      pace_holds ? pace_hold_ms / double(pace_holds) : 0.0, pace_hold_max_ms,
                      waited_ms);
        TW2_PortLog(line);
        pace_holds = 0;
        pace_hold_ms = pace_hold_max_ms = 0.0;
      }
    }
    prev_slack_ms = waited_ms;
    last_release = std::chrono::steady_clock::now();
  }
  // work1009b: pacing holds are excluded -- counting them here fed
  // artificial slack into late-input and inflated the wait stats.
  const auto waited = release_ready - waiting;
  frame_stats::OnGameThreadWait(std::chrono::duration<double, std::milli>(waited).count());
  // tw2de (2026-10-19, tw2de_late_input): this frame's slack (the game thread only: one Swap at a time).
  {
    // The game's frame interval (the game thread only), averaged over about 16 frames.
    const uint64_t at = uint64_t(
        std::chrono::duration_cast<std::chrono::microseconds>(release_ready.time_since_epoch())
            .count());
    if (g_last_queue_us && at > g_last_queue_us) {
      const uint64_t gap = std::min<uint64_t>(at - g_last_queue_us, 1'000'000);
      const uint64_t avg = g_frame_interval_us.load(std::memory_order_relaxed);
      g_frame_interval_us.store(avg ? avg + (int64_t(gap) - int64_t(avg)) / 16 : gap, std::memory_order_relaxed);
    }
    g_last_queue_us = at;
  }
  g_slack_us[g_slack_next] =
      uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(waited).count()) +
      g_applied_delay_us.exchange(0, std::memory_order_relaxed);
  g_slack_next = (g_slack_next + 1) % kSlackFrames;
  g_slack_count = std::min(g_slack_count + 1, kSlackFrames);
  return done;
}

bool IsCurrent() { return t_render_thread; }
uint64_t ItemSerial() { return g_item_serial; }

uint64_t FramesDone() {
  std::lock_guard lock(g_mutex);
  return g_frames_done;
}

void Drain() {
  std::unique_lock lock(g_mutex);
  if (!g_running || std::this_thread::get_id() == g_thread_id)
    return;
  // TW2 (port 105, tw2de_renut_lockfree_queue): with the ring, the items queued are its claimed positions.
  const uint64_t target = LockfreeOn() ? g_enqueue.load(std::memory_order_acquire) : g_items_queued;
  WakeForWaitLocked();  // tw2de (from sa2-nx) (tw2de_renut_wake_batch)
  ++g_done_waiters;  // tw2de (from sa2-nx) (tw2de_renut_done_notify_waiters)
  g_done_cv.wait(lock, [target] { return !g_running || g_items_done >= target; });
  --g_done_waiters;
}

double BusyMsThisFrame() {
  return std::chrono::duration<double, std::milli>(g_busy + (Clock::now() - g_item_start) - g_waited).count();
}

void RequestIdleWork() {
  // work898: store, then wake a sleeping render thread. Before, this only
  // set the flag: a render thread already asleep in g_work_cv (queue
  // empty, exactly when idle work should run) was never woken, and its
  // wait predicate did not mention idle work either, so the deferred
  // completion waited for the next queued item -- or forever, if the
  // guest was waiting on that completion before queueing more.
  // Seq-cst store/load pair with the sleeper's g_waiting store + idle
  // predicate check (the PushRing Dekker shape): if the sleeper has not
  // said it is waiting yet, its predicate check sees the flag; if it has,
  // taking g_mutex before notifying means the notify cannot land between
  // its predicate check and its wait.
  g_idle_work.store(true, std::memory_order_seq_cst);
  if (g_waiting.load(std::memory_order_seq_cst)) {
    {
      std::lock_guard lock(g_mutex);
    }
    g_work_cv.notify_one();
  }
}

double WaitedMsThisFrame() {
  return std::chrono::duration<double, std::milli>(g_waited).count();
}

WaitScope::WaitScope() : start_(Clock::now()), counted_(t_render_thread) {}

WaitScope::~WaitScope() {
  if (counted_)
    g_waited += Clock::now() - start_;
}

void Stop() {
  {
    std::lock_guard lock(g_mutex);
    if (!g_running || g_stopping)
      return;
    g_stopping = true;
  }
  g_accepting.store(false, std::memory_order_seq_cst);  // TW2 (port 105): later pushes run inline; work898 seq_cst, see g_pushers_inflight
  g_work_cv.notify_all();
  g_done_cv.notify_all();
}

} // namespace renut::gpu::render_thread
