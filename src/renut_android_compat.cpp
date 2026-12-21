// Android compat for the ported engine.
//
// Two gaps in bionic that the engine needs and that nothing else in the tree
// fills:
//
//  1. getcontext / setcontext / swapcontext / makecontext. Bionic declares all
//     four and implements none of them. The SDK's fibers (core/fiber_posix.cpp)
//     are the caller. The offsets below were measured, not assumed: compiled
//     with the NDK r30 clang for aarch64-linux-android29 and read out of the
//     object's data section. mcontext_t starts at 176 in ucontext_t, regs at 8
//     (31 x 8 bytes), sp at 256, pc at 264. The static_asserts below fail the
//     build if a future NDK moves them, which is the point: a wrong offset
//     corrupts a fiber instead of failing to build.
//
//  2. pthread_cond_clockwait. It is API 30 and this port builds for android-29.
//     Implemented over pthread_cond_timedwait, which only takes a CLOCK_REALTIME
//     deadline, so a monotonic deadline is converted through the current time.
//
// Not exercised yet by the port's single-threaded HLE path: the fiber entry
// points compile and link, and their correctness under a real guest thread is
// unverified.

#include <android/log.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdarg>
#include <ctime>
#include <pthread.h>
#include <ucontext.h>

#if defined(__aarch64__)

namespace {

constexpr size_t kRegsOff = offsetof(mcontext_t, regs);
constexpr size_t kSpOff = offsetof(mcontext_t, sp);
constexpr size_t kPcOff = offsetof(mcontext_t, pc);

static_assert(offsetof(ucontext_t, uc_mcontext) == 176, "ucontext_t::uc_mcontext moved");
static_assert(kRegsOff == 8, "mcontext_t::regs moved");
static_assert(kSpOff == 256, "mcontext_t::sp moved");
static_assert(kPcOff == 264, "mcontext_t::pc moved");

// x19..x30 sit at regs + 19 * 8; sp and pc are their own fields.
constexpr size_t kX19 = kRegsOff + 19 * 8;  // 160
constexpr size_t kX21 = kRegsOff + 21 * 8;  // 176
constexpr size_t kX23 = kRegsOff + 23 * 8;  // 192
constexpr size_t kX25 = kRegsOff + 25 * 8;  // 208
constexpr size_t kX27 = kRegsOff + 27 * 8;  // 224
constexpr size_t kX29 = kRegsOff + 29 * 8;  // 240

// Runs when a context made by makecontext returns: x19 holds uc_link (callee
// saved, so the fiber function cannot clobber it), and setcontext never returns.
extern "C" __attribute__((naked, noreturn)) void tw2_uctx_link_trampoline(void) {
  __asm__ __volatile__(
      "mov x0, x19\n\t"
      "b setcontext\n\t");
}

}  // namespace

extern "C" {

// tw2de (2026-12-21): whether the guest uses the context switches at all. If these counters stay at zero in a run,
// the saved-register offset problem in this file cannot be the cause of anything and is left for its own build.
namespace {
std::atomic<uint64_t> g_ctx_get{0};
std::atomic<uint64_t> g_ctx_set{0};
std::atomic<uint64_t> g_ctx_swap{0};
std::atomic<uint64_t> g_ctx_make{0};
void CountContext(std::atomic<uint64_t>& counter, const char* what) {
  const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 4 || n % 600 == 0)
    __android_log_print(ANDROID_LOG_INFO, "Witcher2Context", "%s %llu so far", what,
                        static_cast<unsigned long long>(n));
}
}  // namespace

int getcontext(ucontext_t* uc) {
  CountContext(g_ctx_get, "getcontext");
  if (uc == nullptr) {
    errno = EINVAL;
    return -1;
  }
  __u64* r = uc->uc_mcontext.regs;
  __asm__ __volatile__(
      "stp x19, x20, [%0, #160]\n\t"
      "stp x21, x22, [%0, #176]\n\t"
      "stp x23, x24, [%0, #192]\n\t"
      "stp x25, x26, [%0, #208]\n\t"
      "stp x27, x28, [%0, #224]\n\t"
      "stp x29, x30, [%0, #240]\n\t"
      :
      : "r"(r)
      : "memory");
  uint64_t sp = 0;
  __asm__ __volatile__("mov %0, sp" : "=r"(sp));
  uc->uc_mcontext.sp = sp;
  // Resume after this call, the way getcontext is defined to.
  uc->uc_mcontext.pc = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
  return 0;
}

int setcontext(const ucontext_t* uc) {
  CountContext(g_ctx_set, "setcontext");
  if (uc == nullptr) {
    errno = EINVAL;
    return -1;
  }
  const __u64* r = uc->uc_mcontext.regs;
  const uint64_t sp = uc->uc_mcontext.sp;
  const uint64_t pc = uc->uc_mcontext.pc;
  __asm__ __volatile__(
      "ldp x19, x20, [%0, #160]\n\t"
      "ldp x21, x22, [%0, #176]\n\t"
      "ldp x23, x24, [%0, #192]\n\t"
      "ldp x25, x26, [%0, #208]\n\t"
      "ldp x27, x28, [%0, #224]\n\t"
      "ldp x29, x30, [%0, #240]\n\t"
      "mov sp, %1\n\t"
      "br %2\n\t"
      :
      : "r"(r), "r"(sp), "r"(pc)
      : "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x29",
        "x30", "memory");
  __builtin_unreachable();
}

int swapcontext(ucontext_t* oucp, const ucontext_t* ucp) {
  CountContext(g_ctx_swap, "swapcontext");
  if (oucp == nullptr || ucp == nullptr) {
    errno = EINVAL;
    return -1;
  }
  __u64* save = oucp->uc_mcontext.regs;
  uint64_t sp = 0;
  __asm__ __volatile__(
      "stp x19, x20, [%1, #160]\n\t"
      "stp x21, x22, [%1, #176]\n\t"
      "stp x23, x24, [%1, #192]\n\t"
      "stp x25, x26, [%1, #208]\n\t"
      "stp x27, x28, [%1, #224]\n\t"
      "stp x29, x30, [%1, #240]\n\t"
      "mov %0, sp\n\t"
      : "=r"(sp)
      : "r"(save)
      : "memory");
  oucp->uc_mcontext.sp = sp;
  // This frame dies here, so the resume point is the caller's continuation.
  oucp->uc_mcontext.pc =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
  setcontext(ucp);
  return -1;
}

void makecontext(ucontext_t* uc, void (*fn)(void), int argc, ...) {
  CountContext(g_ctx_make, "makecontext");
  if (uc == nullptr || fn == nullptr) {
    return;
  }
  uintptr_t top = reinterpret_cast<uintptr_t>(uc->uc_stack.ss_sp) + uc->uc_stack.ss_size;
  top &= ~static_cast<uintptr_t>(15);  // the aarch64 ABI keeps sp 16-byte aligned
  __u64* r = uc->uc_mcontext.regs;
  for (int i = 0; i < 31; ++i) {
    r[i] = 0;
  }
  uc->uc_mcontext.sp = top;
  uc->uc_mcontext.pc = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn));
  // A fresh context has no return address, so a returning fiber lands in the
  // trampoline with uc_link in x19.
  r[19] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(uc->uc_link));
  r[30] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&tw2_uctx_link_trampoline));
  va_list ap;
  va_start(ap, argc);
  for (int i = 0; i < argc && i < 8; ++i) {
    r[i] = va_arg(ap, uint64_t);
  }
  va_end(ap);
}

int pthread_cond_clockwait(pthread_cond_t* cond, pthread_mutex_t* mutex, clockid_t clock_id,
                           const struct timespec* abstime) {
  if (abstime == nullptr) {
    return pthread_cond_wait(cond, mutex);
  }
  if (clock_id == CLOCK_REALTIME) {
    return pthread_cond_timedwait(cond, mutex, abstime);
  }
  struct timespec now {};
  if (clock_gettime(clock_id, &now) != 0) {
    return errno;
  }
  struct timespec rel {};
  rel.tv_sec = abstime->tv_sec - now.tv_sec;
  rel.tv_nsec = abstime->tv_nsec - now.tv_nsec;
  if (rel.tv_nsec < 0) {
    rel.tv_sec -= 1;
    rel.tv_nsec += 1000000000L;
  }
  if (rel.tv_sec < 0) {
    return ETIMEDOUT;
  }
  struct timespec deadline {};
  if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
    return errno;
  }
  deadline.tv_sec += rel.tv_sec;
  deadline.tv_nsec += rel.tv_nsec;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000L;
  }
  return pthread_cond_timedwait(cond, mutex, &deadline);
}

}  // extern "C"

#endif  // __aarch64__

// ---------------------------------------------------------------------------
// The __real_* counterparts of glibc's -Wl,--wrap allocator and mutex hooks.
// (Includes go here because everything above this point is the ucontext block.)
//
// renut_engine/gpu/nx_shaders/thread_alloc.cpp is written for that scheme: its
// __wrap_malloc and friends call __real_malloc, expecting the linker to have
// renamed the libc symbol. Bionic has no such scheme, and this port passes no
// --wrap flags, so those objects are still pulled in and still reference the
// __real_* names. With nothing wrapped, a forwarder can call the libc function
// directly: there is no rename left to send the call back into itself.
//
// Signatures are copied from that file's own extern "C" block (lines 30-37 and
// 737-741), not guessed.
//
// DEBT: __real___malloc_lock is a no-op. glibc uses it to serialise malloc;
// bionic's allocator locks internally, so the hook has nothing to do. Cost at
// runtime: none on Android, and the engine's own slab accounting is unaffected.
// ---------------------------------------------------------------------------
#include <cstdlib>
#include <malloc.h>
#include <pthread.h>

extern "C" {
struct _reent;  // only ever passed through; the pointer is unused here

void* __real_malloc(size_t size) { return malloc(size); }
void* __real_calloc(size_t count, size_t size) { return calloc(count, size); }
void* __real_realloc(void* ptr, size_t size) { return realloc(ptr, size); }
void __real_free(void* ptr) { free(ptr); }

int __real_pthread_mutex_lock(pthread_mutex_t* m) { return pthread_mutex_lock(m); }
void __real___malloc_lock(struct _reent* r) { (void)r; }

void* __real__malloc_r(struct _reent* r, size_t size) {
  (void)r;
  return malloc(size);
}
void* __real__calloc_r(struct _reent* r, size_t count, size_t size) {
  (void)r;
  return calloc(count, size);
}
void* __real__realloc_r(struct _reent* r, void* ptr, size_t size) {
  (void)r;
  return realloc(ptr, size);
}
void* __real__memalign_r(struct _reent* r, size_t align, size_t size) {
  (void)r;
  return memalign(align, size);
}
void __real__free_r(struct _reent* r, void* ptr) {
  (void)r;
  free(ptr);
}
}  // extern "C"
