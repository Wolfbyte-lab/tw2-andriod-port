/**
 * @file    gpu/guest/guest_memory.h
 * @brief   Guest virtual address translation for the renderer.
 */
#pragma once

#include <atomic>

#include <rex/platform.h>
#include <rex/system/kernel_state.h>
#include <rex/types.h>

namespace renut::gpu {

namespace detail {
// tw2de (2026-10-19, render-thread proposal 11): the guest memory bases, read once (they never change after
// Memory::Initialize): one load at a translation instead of the kernel state -> memory -> base chain (603 sites).
inline std::atomic<u8 *> g_guest_vbase{nullptr};
inline std::atomic<u8 *> g_guest_pbase{nullptr};
[[gnu::noinline, gnu::cold]] inline void LoadGuestBases() {
  rex::memory::Memory *memory = REX_KERNEL_MEMORY();
  g_guest_vbase.store(memory->virtual_membase(), std::memory_order_relaxed);
  g_guest_pbase.store(memory->physical_membase(), std::memory_order_relaxed);
}
inline u8 *GuestPhysicalBase() {
  u8 *base = g_guest_pbase.load(std::memory_order_relaxed);
  if (!base) [[unlikely]] {
    LoadGuestBases();
    base = g_guest_pbase.load(std::memory_order_relaxed);
  }
  return base;
}
inline u8 *GuestVirtualBase() {
  u8 *base = g_guest_vbase.load(std::memory_order_relaxed);
  if (!base) [[unlikely]] {
    LoadGuestBases();
    base = g_guest_vbase.load(std::memory_order_relaxed);
  }
  return base;
}
} // namespace detail

// Host pointer for a guest VA, or nullptr for VA 0.
template <typename T>
inline T *GuestPtr(u32 guest_address) {
  if (!guest_address)
    return nullptr;
  // work690-cpu: on Android/Linux/Switch this is byte-for-byte what
  // Memory::TranslateVirtual expands to (xmemory.h: no heap has a host
  // offset off Win32/macOS-arm64, PhysicalHostOffset is 0 and
  // PhysicalHeap::Initialize checks every heap agrees), so the cached
  // base + address IS the runtime's translation, not an approximation
  // of it. The 2026-12-14 note that stood here claimed a heap lookup
  // per access and a different host offset for the physical window;
  // neither is true of the SDK header this compiles against, and the
  // generated guest code itself addresses base + guest address. What
  // the old form actually paid per call was
  // current_kernel_state()->memory() (a TLS/function chain) to reload
  // a base that never changes after Memory::Initialize. Win32 and
  // macOS-arm64 keep the runtime call, where the offset is real.
  // No escape flag: there is no second semantics to escape to on
  // Android, and a flag check per call would re-add the cost removed.
#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && defined(__aarch64__))
  return REX_KERNEL_MEMORY()->TranslateVirtual<T *>(guest_address);
#else
  return reinterpret_cast<T *>(detail::GuestVirtualBase() + guest_address);
#endif
}

// Host pointer for a GPU physical address (fetch constants, index buffer
// addresses): the low 29 bits index physical memory.
template <typename T>
inline T *GuestPhysicalPtr(u32 physical_address) {
  return reinterpret_cast<T *>(detail::GuestPhysicalBase() + (physical_address & 0x1FFFFFFF));  // TranslatePhysical
}

} // namespace renut::gpu
