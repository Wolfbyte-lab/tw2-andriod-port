// tw2de (2026-10-16): two renderers in one NRO. `tw2de_renderer` chooses at boot:
//   "native": tw2de's own native renderer (app/src/me), the default and the exact reference;
//   "renut":  Renut's Direct3D-level renderer (github.com/masterspike52/reNut, imported by tools/renut_gpu_import.py
//             into app/src/renut_engine/gpu), which runs N&B's Direct3D natively through plume: no PM4, no EDRAM tiles.
// Every hook of either renderer is always linked; each runs its renderer's code only when that renderer is chosen and
// the game's original function otherwise. At the addresses both hook (tw2de_shared_hooks.h) tw2de's hook calls
// Renut's side, renut_native_sub_X, when Renut's renderer is chosen.
#pragma once

#include <atomic>
#include <cstdint>

#include <rex/hook.h>
#include <rex/ppc.h>

// tw2de (2026-12-14): Video::GuestDevice(), the identity the device hooks check against.
#include "renut_engine/gpu/backend/video.h" 

// tw2de (2026-12-15): the device the guest's own D3D code finds through the kernel's VdGlobalDevice (renut's
// accessor, defined in d3d_native.h). The device hooks below fall back to it when the guest passes 0 as the device.
namespace renut::gpu::native {
uint32_t GlobalDevice();
}  // namespace renut::gpu::native

namespace tw2de::renut_gpu {

// tw2de_renderer == "renut", read once (the choice holds for the session). tw2de (2026-10-19): inline, a byte load
// after the first call (every Direct3D hook asks).
namespace detail {
extern int8_t g_active;  // 1 renut, -1 not, 0 not read yet
bool LatchActive();
}  // namespace detail
inline bool Active() {
  const int8_t a = detail::g_active;
  return a ? a > 0 : detail::LatchActive();
}

// tw2de (2026-12-10): a hook whose address is now correct replaces a guest function the guest really calls, so a
// wrong assumption about its arguments has to fail visibly and hand the call back. NoteHook writes one line naming
// the hook, the guest function it was installed on and the argument registers; it is called before renut's hook
// runs, so a fault inside that hook still leaves the hook and its arguments in the log.
void NoteHook(const char* hook, const char* symbol, const char* what, unsigned long long n, void* ctx);

// tw2de (2026-10-28, tw2de_diag_hook_time): the time the game's threads spend in Renut's Direct3D hooks, per hook
// and in all (the outermost hook's only), reported every 10 s ([hooktime], HookTimeReport). Off: one byte load and a
// branch a call.
namespace detail {
extern int8_t g_hook_time;  // 1 on, -1 off, 0 not read yet
bool LatchHookTime();
extern thread_local uint32_t t_hook_depth;
}  // namespace detail
inline bool HookTimeOn() {
  const int8_t a = detail::g_hook_time;
  return a ? a > 0 : detail::LatchHookTime();
}
inline uint64_t HookTicks() {
#if defined(__aarch64__)
  uint64_t v;
  asm volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
#else
  return 0;
#endif
}
struct HookStat {
  const char *name;
  std::atomic<uint64_t> ticks{0}, calls{0};
  HookStat *next = nullptr;
  explicit HookStat(const char *n);
};
struct HookTimer {
  HookStat *stat = nullptr;
  uint64_t start = 0;
  explicit HookTimer(HookStat &s) {
    if (!HookTimeOn())
      return;
    stat = &s;
    ++detail::t_hook_depth;
    start = HookTicks();
  }
  ~HookTimer() {
    if (!stat)
      return;
    const uint64_t ticks = HookTicks() - start;
    stat->ticks.fetch_add(ticks, std::memory_order_relaxed);
    stat->calls.fetch_add(1, std::memory_order_relaxed);
    if (--detail::t_hook_depth == 0)
      NoteOuterHookTicks(ticks);
  }
  static void NoteOuterHookTicks(uint64_t ticks);
};
// The report, every 10 s (render/draw.cpp calls it each frame; 'frames' is its frame counter).
void HookTimeReport(uint64_t frames);

}  // namespace tw2de::renut_gpu

#define TW2DE_RENUT_HOOK_TIMER(name)                                                   \
  static ::tw2de::renut_gpu::HookStat tw2de_hook_stat_(name);                        \
  const ::tw2de::renut_gpu::HookTimer tw2de_hook_timer_(tw2de_hook_stat_)

// Renut's hook at an address tw2de does not hook.
#define TW2DE_RENUT_HOOK(subroutine, function)                                         \
  REX_EXTERN(__imp__##subroutine);                                                     \
  extern "C" REX_FUNC(subroutine) {                                                    \
    if (::tw2de::renut_gpu::Active()) {                                                \
      TW2DE_RENUT_HOOK_TIMER(#function);                                               \
      ::rex::ppc::HostToGuestFunction<function>(ctx, base);                            \
      return;                                                                          \
    }                                                                                  \
    __imp__##subroutine(ctx, base);                                                    \
  }

// tw2de (2026-12-10): the renamed hooks. Every one of the D3D device hooks is a method whose first argument is the
// device object, so the call is refused unless that argument is a plausible guest address; the refusal is logged and
// the guest body runs, exactly as it would with the renderer not chosen. Nothing about the guest's own state is
// touched before the guard passes.
#define TW2DE_RENUT_DEVICE_HOOK(subroutine, function)                                          \
  REX_EXTERN(__imp__##subroutine);                                                             \
  extern "C" REX_FUNC(subroutine) {                                                            \
    static std::atomic<unsigned long long> tw2de_hook_calls_{0};                                \
    const unsigned long long tw2de_hook_n_ =                                                    \
        tw2de_hook_calls_.fetch_add(1, std::memory_order_relaxed) + 1;                          \
    if (!::tw2de::renut_gpu::Active()) {                                                        \
      __imp__##subroutine(ctx, base);                                                           \
      return;                                                                                   \
    }                                                                                           \
    uint32_t tw2de_self_ = static_cast<uint32_t>(ctx.r3.u64);                                 \
    /* tw2de (2026-12-15): a device call whose device argument is 0 has not lost the device:  \
       the guest's own D3D code finds it through the kernel's VdGlobalDevice, so take that    \
       one instead of refusing. This is how the ring-buffer and fence calls arrive when the   \
       guest thread that makes them holds no device (a callback run from its own register     \
       state), and refusing them left the guest body to dereference the 0 it passed.          \
       Anything the global does not answer to is refused exactly as before. */                \
    bool tw2de_from_global_ = false;                                                          \
    if (tw2de_self_ == 0) {                                                                   \
      const uint32_t tw2de_global_ = ::renut::gpu::native::GlobalDevice();                    \
      if (tw2de_global_ != 0 && tw2de_global_ == ::renut::gpu::Video::GuestDevice()) {        \
        tw2de_self_ = tw2de_global_;                                                          \
        ctx.r3.u64 = tw2de_global_;                                                           \
        tw2de_from_global_ = true;                                                            \
      }                                                                                       \
    }                                                                                         \
    /* tw2de (2026-12-14): the device block this port creates is allocated from the guest's     \
       physical heap, which is 0xA0000000-0xBFFFFFFF, so a plain "< 0x80000000" range check      \
       refused every single device call - 0xAFD70000 is a real guest address, not a host         \
       pointer. The port knows the device it made, so that object is accepted by identity; the   \
       old range still guards everything else. */                                                \
    const bool tw2de_is_our_device_ =                                                           \
        tw2de_self_ != 0 && tw2de_self_ == ::renut::gpu::Video::GuestDevice();                   \
    if (!tw2de_is_our_device_ && (tw2de_self_ < 0x1000u || tw2de_self_ >= 0x80000000u)) {        \
      if (tw2de_hook_n_ <= 3 || (tw2de_hook_n_ % 1000) == 0)                                    \
        ::tw2de::renut_gpu::NoteHook(#function, #subroutine,                                     \
                                     "refused, r3 is not a guest object and not our device",     \
                                     tw2de_hook_n_, &ctx);                                       \
      __imp__##subroutine(ctx, base);                                                           \
      return;                                                                                   \
    }                                                                                           \
    if (tw2de_from_global_)                                                                     \
      ::tw2de::renut_gpu::NoteHook(#function, #subroutine,                                      \
                                   "ACCEPTED the device from VdGlobalDevice (r3 was 0)",        \
                                   tw2de_hook_n_, &ctx);                                        \
    else if (tw2de_hook_n_ == 1)                                                                \
      ::tw2de::renut_gpu::NoteHook(#function, #subroutine,                                      \
                                   "ACCEPTED the device handle (headline: the hooks are live)", \
                                   tw2de_hook_n_, &ctx);                                        \
    else if (tw2de_hook_n_ <= 3 || (tw2de_hook_n_ % 1000) == 0)                                 \
      ::tw2de::renut_gpu::NoteHook(#function, #subroutine, "entered", tw2de_hook_n_, &ctx);      \
    TW2DE_RENUT_HOOK_TIMER(#function);                                                          \
    ::rex::ppc::HostToGuestFunction<function>(ctx, base);                                       \
  }

// Same, for the one hook whose first argument is not an object: Direct3D_CreateDevice takes the adapter index in r3,
// so there is nothing to range-check. It still writes its line before renut's hook runs.
#define TW2DE_RENUT_HOOK_LOGGED(subroutine, function)                                          \
  REX_EXTERN(__imp__##subroutine);                                                             \
  extern "C" REX_FUNC(subroutine) {                                                            \
    static std::atomic<unsigned long long> tw2de_hook_calls_{0};                                \
    const unsigned long long tw2de_hook_n_ =                                                    \
        tw2de_hook_calls_.fetch_add(1, std::memory_order_relaxed) + 1;                          \
    if (!::tw2de::renut_gpu::Active()) {                                                        \
      __imp__##subroutine(ctx, base);                                                           \
      return;                                                                                   \
    }                                                                                           \
    if (tw2de_hook_n_ <= 3 || (tw2de_hook_n_ % 1000) == 0)                                      \
      ::tw2de::renut_gpu::NoteHook(#function, #subroutine, "entered", tw2de_hook_n_, &ctx);      \
    TW2DE_RENUT_HOOK_TIMER(#function);                                                          \
    ::rex::ppc::HostToGuestFunction<function>(ctx, base);                                       \
  }

// Renut's hook at an address tw2de hooks too: its side only, for tw2de's hook to call.
#define TW2DE_RENUT_HOOK_SHARED(subroutine, function)                                  \
  extern "C" void renut_native_##subroutine(PPCContext& ctx, uint8_t* base) {          \
    TW2DE_RENUT_HOOK_TIMER(#function);                                                 \
    ::rex::ppc::HostToGuestFunction<function>(ctx, base);                              \
  }

// Renut's raw hooks (the body follows the macro, as after REX_HOOK_RAW).
#define TW2DE_RENUT_HOOK_RAW(subroutine)                                               \
  REX_EXTERN(__imp__##subroutine);                                                     \
  static void tw2de_renut_raw_##subroutine(PPCContext& ctx, uint8_t* base);            \
  extern "C" REX_FUNC(subroutine) {                                                    \
    if (::tw2de::renut_gpu::Active()) {                                                \
      TW2DE_RENUT_HOOK_TIMER(#subroutine);                                             \
      tw2de_renut_raw_##subroutine(ctx, base);                                         \
      return;                                                                          \
    }                                                                                  \
    __imp__##subroutine(ctx, base);                                                    \
  }                                                                                    \
  static void tw2de_renut_raw_##subroutine([[maybe_unused]] PPCContext& __restrict ctx, uint8_t* base)

#define TW2DE_RENUT_HOOK_RAW_SHARED(subroutine)                                        \
  static void tw2de_renut_raw_shared_##subroutine(PPCContext& ctx, uint8_t* base);     \
  extern "C" void renut_native_##subroutine(PPCContext& ctx, uint8_t* base) {           \
    TW2DE_RENUT_HOOK_TIMER(#subroutine);                                               \
    tw2de_renut_raw_shared_##subroutine(ctx, base);                                    \
  }                                                                                    \
  static void tw2de_renut_raw_shared_##subroutine([[maybe_unused]] PPCContext& __restrict ctx, uint8_t* base)

// For tw2de's own renderer hooks, first thing in their body: with Renut's renderer chosen, Renut's side at a shared
// address (TW2DE_RENUT_YIELD_SHARED) or the game's original (TW2DE_RENUT_YIELD), and nothing of tw2de's renderer.
#define TW2DE_RENUT_YIELD_SHARED(subroutine)                                           \
  if (::tw2de::renut_gpu::Active()) {                                                  \
    renut_native_##subroutine(ctx, base);                                              \
    return;                                                                            \
  }
#define TW2DE_RENUT_YIELD(subroutine)                                                  \
  if (::tw2de::renut_gpu::Active()) {                                                  \
    __imp__##subroutine(ctx, base);                                                    \
    return;                                                                            \
  }
