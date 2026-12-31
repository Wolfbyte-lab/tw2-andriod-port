// TW2 (2026-11-12): the game's busy waits made to give the core away.
//
// sub_82FD4BF8(list, value, counters) is the job system's wait for earlier work: list {int *items, count} (sorted
// ascending), it finds the last item <= value (from the end; none, or value below items[0]: no wait) and spins until
// [counters +0x54] <= [counters +0x60] - item (signed compares), re-reading the word. On the Xbox 360 (six hardware
// threads) a spinning thread costs little; here the main thread and three job workers spun in it most of the time
// (rex_profile.log, the prologue cutscene: 42% of the main thread's samples, 88-93% of three workers': about one of the
// Switch's three cores) while the threads that would move the counter waited for a core. The same wait, natively,
// with a yield between reads (std::this_thread::yield: other threads of the same priority on the core run first).
// tw2de_spin_yield off: the game's own loop.
#include <rex/cvar.h>
#include <rex/hook.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "src/tw2_real_fix.h"  // F37: spin-wait backoff decision

extern "C" bool TW2_FlagFilePresent(const char *name);

REXCVAR_DEFINE_BOOL(tw2de_spin_yield, true, "tw2de",
                    "The job system's wait for earlier work (sub_82FD4BF8) yields the core between reads instead of "
                    "spinning")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82FD4BF8);

namespace {
int32_t Load(const uint8_t *base, uint32_t va) {
  // work898: an unaligned guest word through std::atomic<uint32_t> is UB
  // and can fault the host thread; read it byte-wise (big-endian) instead,
  // as the interpreter's Load32 does. Aligned words keep the atomic load.
  const uint8_t *p = base + va;
  if ((reinterpret_cast<uintptr_t>(p) & 3u) != 0u)
    return int32_t((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                   (uint32_t(p[2]) << 8) | uint32_t(p[3]));
  const uint32_t w = reinterpret_cast<const std::atomic<uint32_t> *>(p)->load(std::memory_order_acquire);
  return int32_t(__builtin_bswap32(w));
}
}  // namespace

extern "C" REX_FUNC(sub_82FD4BF8) {
  if (!REXCVAR_GET(tw2de_spin_yield)) {
    __imp__sub_82FD4BF8(ctx, base);
    return;
  }
  const uint32_t list = ctx.r3.u32, counters = ctx.r5.u32;
  const int32_t value = ctx.r4.s32;
  const uint32_t count = uint32_t(Load(base, list + 4));
  if (count <= 1)
    return;
  const uint32_t items = uint32_t(Load(base, list));
  if (value < Load(base, items))
    return;
  for (int32_t i = int32_t(count) - 2; i >= 0; --i) {
    const int32_t item = Load(base, items + uint32_t(i) * 4);
    if (value < item)
      continue;
    // work898: int64 limit; the int32 subtraction was signed-overflow UB
    // for counter/item values near the extremes.
    const int64_t limit = int64_t(Load(base, counters + 0x60)) - int64_t(item);
    // F37: escalating backoff (spin, yield, then 50-200 us sleeps;
    // tw2_real_fix::SpinWaitAction). Yield-only could still burn the
    // whole core when no same-priority thread was runnable on it --
    // the core the IO/render/job threads needed to move the counter.
    for (uint32_t spins = 0; int64_t(Load(base, counters + 0x54)) > limit; ++spins) {
      switch (tw2_real_fix::SpinWaitAction(spins)) {
      case tw2_real_fix::SpinAction::kSpin:
        break;
      case tw2_real_fix::SpinAction::kYield:
        std::this_thread::yield();
        break;
      case tw2_real_fix::SpinAction::kSleep:
        std::this_thread::sleep_for(
            std::chrono::microseconds(tw2_real_fix::SpinSleepUs(spins)));
        break;
      }
    }
    return;
  }
}

// TW2 (2026-11-12): the main thread's wait while a movie (or another blocking state) plays. sub_824DCDE8 runs, at
// 0x824DD4F8, "while (game->vfunc180()) { sub_82F751C8(); game->[60]->vfunc40(); }": sub_82F751C8 clears a flag
// (lwarx / stwcx.), the second call polls the pads (XamInputGetState for 4 users through sub_82EDF1E8). Nothing in it
// waits: on the console at stock clocks the main thread spent 80-86% of a core there during the intro movie, the core
// the two movie decoder threads needed (the movie and its sound fell behind: audio out found no data 500-1,450 times
// in 10 s). Here the flag call from that loop (return address 0x824DD4FC) first sleeps tw2de_movie_wait_sleep_us: the
// pads are still read every turn, a turn takes that much longer. 0: the game's loop.
REXCVAR_DEFINE_INT32(tw2de_movie_wait_sleep_us, 1000, "tw2de",
                     "The main thread's wait loop while a movie plays sleeps this long a turn (0: spins as the game "
                     "does)")
    .range(0, 16000);

REX_EXTERN(__imp__sub_82F751C8);
extern "C" REX_FUNC(sub_82F751C8) {
  if (uint32_t(ctx.lr) == 0x824DD4FCu) {
    if (const int32_t us = REXCVAR_GET(tw2de_movie_wait_sleep_us); us > 0)
      std::this_thread::sleep_for(std::chrono::microseconds(us));
  }
  __imp__sub_82F751C8(ctx, base);
}

// TW2 (2026-11-12): the job system's "help until the batch is done" loop (sub_82FD5B28: while the batch's count at +84
// is above 0, claim a job with sub_82FD4E70 and run it) spins when every job is claimed but some still run on the
// other threads: claim (an interlocked increment on the batch's shared word), nothing, read the count, claim again.
// On the Switch's three cores the workers that run those jobs share the cores with the main thread (its loop and the
// claim: 7-12 % of it in the prologue). An empty claim from that loop yields the core first. The same claims, the
// same order of everything that happens: only the time between two of them.
REXCVAR_DEFINE_BOOL(tw2de_job_help_yield, true, "tw2de",
                    "TW2: the job system's wait for a batch's last jobs (sub_82FD5B28) yields the core after an empty "
                    "claim instead of spinning on it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82FD4E70);
extern "C" REX_FUNC(sub_82FD4E70) {
  const uint32_t lr = uint32_t(ctx.lr);
  __imp__sub_82FD4E70(ctx, base);
  // F37: same backoff shape as the job wait: a helper that keeps
  // claiming nothing sleeps briefly instead of yield-spinning; a
  // successful claim resets the streak.
  // work690-cpu: the streak also decays with time. It was
  // thread_local and only ever reset by a successful claim, so a
  // helper that once waited out a long batch carried a streak in
  // the hundreds into the next, unrelated batch and its very first
  // empty claim there slept the full 200 us -- wake latency bought
  // by a wait that was already over. A gap over 5 ms since the
  // last empty claim is a new wait, not a continuation
  // (tw2_real_fix::JobHelpNextStreak). The clock read rides only
  // empty claims, which already yield/sleep. Escape restores the
  // never-decaying streak.
  thread_local uint32_t empty_claims = 0;
  thread_local std::chrono::steady_clock::time_point last_empty{};
  if (ctx.r3.u32 != 0) {
    empty_claims = 0;
    return;
  }
  if (lr == 0x82FD5B58u && REXCVAR_GET(tw2de_job_help_yield)) {
    static const bool no_decay =
        TW2_FlagFilePresent("tw2-no-job-help-decay.txt");
    const auto now = std::chrono::steady_clock::now();
    const int64_t gap_us =
        last_empty == std::chrono::steady_clock::time_point{}
            ? (int64_t{1} << 62)
            : std::chrono::duration_cast<std::chrono::microseconds>(
                  now - last_empty)
                  .count();
    last_empty = now;
    const uint32_t n =
        no_decay ? ++empty_claims
                 : (empty_claims =
                        tw2_real_fix::JobHelpNextStreak(empty_claims, gap_us));
    if (tw2_real_fix::SpinWaitAction(n) == tw2_real_fix::SpinAction::kSleep)
      std::this_thread::sleep_for(
          std::chrono::microseconds(tw2_real_fix::SpinSleepUs(n)));
    else
      std::this_thread::yield();
  }
}
