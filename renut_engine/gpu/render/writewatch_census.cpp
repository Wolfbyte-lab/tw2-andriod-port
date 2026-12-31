// work1010d: guest page write-watch shadow census. See the header.
//
// Physical memory is 512 MiB and the guest reaches it through several
// host views of the same bytes (draw.cpp PhysicalOf): the raw physical
// view the renderer reads (GuestPhysicalPtr), and in the 4 GiB virtual
// window 0xA0000000 / 0xC0000000 (phys = va & 0x1FFFFFFF), 0xE0000000
// (phys = (va & 0x1FFFFFFF) + 0x1000, so physical page 0 has no E view)
// and 0x7F000000 for the first 16 MiB. mprotect is per host mapping, so
// arming one view leaves the others writable: a write through an unarmed
// view is exactly the aliasing hole Xenia issue #1559 describes. The
// census therefore arms every view and counts per-view mprotect failures
// separately, so a miss can be attributed to a view that would not arm.
//
// Writers that never take a CPU store fault in this process are the
// other hole: kernel copies into guest memory (file reads, any DMA-style
// import), GPU resolve/memexport results landed by Vulkan into a host
// buffer and only then memcpy'd (that memcpy faults if it goes through
// an armed view, and is a miss if it goes through an unarmed one), and
// host writers using a view the census failed to arm. The census does
// not try to plug these; it counts them, which is the datum that decides
// whether a real write-watch needs explicit dirty-marking at those sites
// (the WrotePagesLocked / MarkStoreCardsAt pattern) or is dead outright.

#include "renut_engine/gpu/render/writewatch_census.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#if defined(__ANDROID__) || defined(__linux__)
#include <csignal>
#include <ctime>
#include <sys/mman.h>
#include <unistd.h>
#define TW2WW_POSIX 1
#else
#define TW2WW_POSIX 0
#endif

#include <rex/system/xmemory.h>

#include "renut_engine/gpu/guest/guest_memory.h"

extern "C" void TW2_PortLog(const char *msg);
extern "C" bool TW2_FlagFilePresent(const char *name);

namespace tw2ww {
namespace {

constexpr uint32_t kPhysBytes = 0x20000000u;       // 512 MiB
constexpr uint32_t kPages = kPhysBytes >> 12;      // 131072
constexpr int kViews = 5;                          // raw, A, C, E, 7F
constexpr size_t kMaxEntries = 65536;

// Per physical page: 0 never armed, 1 armed read-only in every view that
// would take it, 2 faulted since the last arm (dirty, views writable).
std::atomic<uint8_t> g_state[kPages];

std::atomic<uint64_t> g_faults{0};
std::atomic<uint64_t> g_armed_pages{0};
uint64_t g_checks[2] = {};
uint64_t g_changed_dirty[2] = {};
uint64_t g_misses[2] = {};
uint64_t g_false_dirty[2] = {};
uint64_t g_first_sight[2] = {};
uint64_t g_pages_scanned = 0;
uint64_t g_mprotect_calls = 0;
uint64_t g_mprotect_us = 0;
uint64_t g_arm_fail[kViews] = {};
uint64_t g_map_overflow = 0;
uint64_t g_miss_logged = 0;

bool CensusOn() {
  static int8_t state = 0;  // 1 on, -1 off, 0 not read yet
  if (state)
    return state > 0;
  const bool on = TW2_FlagFilePresent("tw2-writewatch-census.txt");
  state = on ? 1 : -1;
  TW2_PortLog(on ? "[ww-census] write-watch shadow census ON "
                   "(tw2-writewatch-census.txt present); hash still decides"
                 : "[ww-census] write-watch shadow census OFF by default "
                   "(opt in: tw2-writewatch-census.txt, restart)");
  return on;
}

#if TW2WW_POSIX
uint8_t *g_membase = nullptr;   // virtual window base
uint8_t *g_raw = nullptr;       // raw physical view base
bool g_ready = false;
bool g_disabled = false;
struct sigaction g_prev_segv {};
bool g_prev_valid = false;

// Host address of physical page 'page' in view 'view', or nullptr when
// the view does not cover that page.
uint8_t *ViewPage(int view, uint32_t page) {
  const uint32_t phys = page << 12;
  switch (view) {
    case 0:
      return g_raw + phys;
    case 1:
      return g_membase + 0xA0000000u + phys;
    case 2:
      return g_membase + 0xC0000000u + phys;
    case 3:
      return page ? g_membase + 0xE0000000u + phys - 0x1000u : nullptr;
    default:
      return phys < 0x1000000u ? g_membase + 0x7F000000u + phys : nullptr;
  }
}

// Physical page a faulting host address belongs to, or kPages when the
// address is in no view of physical memory.
uint32_t FaultPage(uintptr_t addr) {
  const uintptr_t raw = reinterpret_cast<uintptr_t>(g_raw);
  if (addr >= raw && addr - raw < kPhysBytes)
    return uint32_t((addr - raw) >> 12);
  const uintptr_t base = reinterpret_cast<uintptr_t>(g_membase);
  if (addr < base || addr - base >= 0x100000000ull)
    return kPages;
  const uint32_t va = uint32_t(addr - base);
  if (va >= 0xA0000000u)
    return ((va & 0x1FFFFFFFu) + (va >= 0xE0000000u ? 0x1000u : 0u)) >> 12;
  if (va >= 0x7F000000u && va < 0x80000000u)
    return (va - 0x7F000000u) >> 12;
  return kPages;
}

void ProtectPageViews(uint32_t page, int prot) {
  for (int view = 0; view < kViews; ++view) {
    if (uint8_t *p = ViewPage(view, page))
      ::mprotect(p, 0x1000, prot);
  }
}

// Async-signal-safe by construction: atomics and mprotect only, no log,
// no lock, no allocation. Anything that is not a write to an armed page
// is chained to the handler that was installed before us (the stack-fault
// recovery, and below it the runtime's access-violation callback, which
// still owns committing pages and every genuine fault).
void FaultHandler(int sig, siginfo_t *info, void *ctx) {
  const uintptr_t addr =
      info != nullptr ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
  const uint32_t page = g_ready ? FaultPage(addr) : kPages;
  if (page < kPages &&
      g_state[page].exchange(2, std::memory_order_acq_rel) == 1) {
    g_faults.fetch_add(1, std::memory_order_relaxed);
    g_armed_pages.fetch_sub(1, std::memory_order_relaxed);
    ProtectPageViews(page, PROT_READ | PROT_WRITE);
    return;  // the faulting store runs again
  }
  if (page < kPages && g_state[page].load(std::memory_order_relaxed) == 2) {
    // Another thread faulted this page first and is unprotecting it; make
    // the views writable ourselves rather than chaining a write fault on
    // a page the census armed into the runtime's handler.
    ProtectPageViews(page, PROT_READ | PROT_WRITE);
    return;
  }
  if (g_prev_valid) {
    if ((g_prev_segv.sa_flags & SA_SIGINFO) != 0) {
      if (g_prev_segv.sa_sigaction != nullptr) {
        g_prev_segv.sa_sigaction(sig, info, ctx);
        return;
      }
    } else if (g_prev_segv.sa_handler != nullptr &&
               g_prev_segv.sa_handler != SIG_DFL &&
               g_prev_segv.sa_handler != SIG_IGN) {
      g_prev_segv.sa_handler(sig);
      return;
    }
  }
  ::signal(sig, SIG_DFL);
}

bool EnsureReady() {
  if (g_ready)
    return true;
  if (g_disabled)
    return false;
  const long page_size = ::sysconf(_SC_PAGESIZE);
  g_membase = REX_KERNEL_MEMORY()->virtual_membase();
  g_raw = renut::gpu::GuestPhysicalPtr<uint8_t>(0);
  if (page_size != 0x1000 || g_membase == nullptr || g_raw == nullptr) {
    // A 16 KiB host page would unprotect four census pages per fault and
    // silently miss writes to the other three: refuse rather than lie.
    char line[192];
    std::snprintf(line, sizeof(line),
                  "[ww-census] disabled: host page %ld, membase %p, raw %p",
                  page_size, static_cast<void *>(g_membase),
                  static_cast<void *>(g_raw));
    TW2_PortLog(line);
    g_disabled = true;
    return false;
  }
  struct sigaction sa {};
  sa.sa_sigaction = FaultHandler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  // Publish the chain before installing, as InstallStackFaultRecovery
  // does: a fault in the gap must still find the previous handler.
  g_prev_valid = ::sigaction(SIGSEGV, nullptr, &g_prev_segv) == 0;
  if (::sigaction(SIGSEGV, &sa, nullptr) != 0) {
    TW2_PortLog("[ww-census] disabled: SIGSEGV handler install failed");
    g_disabled = true;
    return false;
  }
  g_ready = true;
  TW2_PortLog("[ww-census] armed views raw/A/C/E/7F, handler chained");
  return true;
}

uint64_t NowUs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000ull + uint64_t(ts.tv_nsec) / 1000;
}

// Arm pages [first, last] read-only in every view. Pages already armed
// are left alone (no syscall, no TLB shootdown): steady-state cost is
// the state scan in BeforeRanges, which the census counts.
void ArmPages(uint32_t first, uint32_t last) {
  bool any = false;
  for (uint32_t page = first; page <= last; ++page) {
    if (g_state[page].exchange(1, std::memory_order_acq_rel) != 1) {
      g_armed_pages.fetch_add(1, std::memory_order_relaxed);
      any = true;
    }
  }
  if (!any)
    return;
  const uint64_t t0 = NowUs();
  for (int view = 0; view < kViews; ++view) {
    uint8_t *lo = ViewPage(view, first);
    uint8_t *hi = ViewPage(view, last);
    if (lo == nullptr && hi == nullptr)
      continue;  // view does not cover this range at all (E page 0, 7F)
    if (lo == nullptr)
      lo = ViewPage(view, first + 1);
    if (hi == nullptr)
      hi = ViewPage(view, last - 1);
    if (lo == nullptr || hi == nullptr || hi < lo)
      continue;
    ++g_mprotect_calls;
    if (::mprotect(lo, size_t(hi - lo) + 0x1000, PROT_READ) != 0)
      ++g_arm_fail[view];
  }
  g_mprotect_us += NowUs() - t0;
}
#endif  // TW2WW_POSIX

struct Entry {
  uint64_t key_a = 0, key_b = 0;  // full key, verified on lookup
  uint64_t last_hash = 0;
  bool seen = false;
};
std::unordered_map<uint64_t, Entry> g_entries;

struct Pending {
  uint64_t map_key = 0;
  uint32_t kind = 0;
  uint32_t phys = 0, size = 0;
  bool dirty = false;
  bool seen_before = false;
  bool active = false;
};
Pending g_pending[8];

uint64_t Mix(uint64_t h, uint64_t v) {
  h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
  return h;
}

void LogTotals() {
  char line[512];
  std::snprintf(
      line, sizeof(line),
      "[ww-census] stream checks %llu miss %llu false-dirty %llu "
      "changed-dirty %llu | texture checks %llu miss %llu false-dirty %llu "
      "changed-dirty %llu | faults %llu armed-pages %llu pages-scanned %llu "
      "mprotect %llu calls %llu us arm-fail raw/A/C/E/7F %llu/%llu/%llu/%llu/%llu "
      "map-overflow %llu",
      (unsigned long long)g_checks[0], (unsigned long long)g_misses[0],
      (unsigned long long)g_false_dirty[0],
      (unsigned long long)g_changed_dirty[0],
      (unsigned long long)g_checks[1], (unsigned long long)g_misses[1],
      (unsigned long long)g_false_dirty[1],
      (unsigned long long)g_changed_dirty[1],
      (unsigned long long)g_faults.load(std::memory_order_relaxed),
      (unsigned long long)g_armed_pages.load(std::memory_order_relaxed),
      (unsigned long long)g_pages_scanned,
      (unsigned long long)g_mprotect_calls,
      (unsigned long long)g_mprotect_us,
      (unsigned long long)g_arm_fail[0], (unsigned long long)g_arm_fail[1],
      (unsigned long long)g_arm_fail[2], (unsigned long long)g_arm_fail[3],
      (unsigned long long)g_arm_fail[4],
      (unsigned long long)g_map_overflow);
  TW2_PortLog(line);
}

}  // namespace

int BeforeRanges(const Range *ranges, int count, uint32_t kind, uint32_t mode) {
#if !TW2WW_POSIX
  (void)ranges; (void)count; (void)kind; (void)mode;
  return -1;
#else
  if (!CensusOn() || count <= 0 || kind > 1)
    return -1;
  uint64_t key_a = Mix(0xC0FFEEull, kind * 2 + mode);
  uint64_t key_b = Mix(0xBADDCAFEull, count);
  uint32_t total = 0;
  for (int i = 0; i < count; ++i) {
    if (!ranges[i].size || ranges[i].phys >= kPhysBytes ||
        ranges[i].size > kPhysBytes - ranges[i].phys)
      return -1;
    key_a = Mix(key_a, (uint64_t(ranges[i].phys) << 32) | ranges[i].size);
    key_b = Mix(key_b, (uint64_t(ranges[i].size) << 32) | ranges[i].phys);
    total += ranges[i].size;
  }
  if (!EnsureReady())
    return -1;
  const uint64_t map_key = key_a ^ (key_b << 1);
  auto it = g_entries.find(map_key);
  if (it == g_entries.end()) {
    if (g_entries.size() >= kMaxEntries) {
      ++g_map_overflow;
      return -1;
    }
    it = g_entries.emplace(map_key, Entry{}).first;
    it->second.key_a = key_a;
    it->second.key_b = key_b;
  } else if (it->second.key_a != key_a || it->second.key_b != key_b) {
    return -1;  // hash collision: skip rather than misattribute
  }
  int token = -1;
  for (int i = 0; i < 8; ++i) {
    if (!g_pending[i].active) {
      token = i;
      break;
    }
  }
  if (token < 0)
    return -1;
  Pending &p = g_pending[token];
  p = Pending{};
  p.active = true;
  p.map_key = map_key;
  p.kind = kind;
  p.phys = ranges[0].phys;
  p.size = total;
  p.seen_before = it->second.seen;
  for (int i = 0; i < count; ++i) {
    const uint32_t first = ranges[i].phys >> 12;
    const uint32_t last = (ranges[i].phys + ranges[i].size - 1) >> 12;
    g_pages_scanned += last - first + 1;
    for (uint32_t page = first; page <= last; ++page)
      p.dirty |= g_state[page].load(std::memory_order_relaxed) == 2;
    ArmPages(first, last);
  }
  return token;
#endif
}

int BeforePtr(const void *data, size_t bytes, uint32_t kind) {
#if !TW2WW_POSIX
  (void)data; (void)bytes; (void)kind;
  return -1;
#else
  if (!CensusOn() || data == nullptr || bytes == 0 || bytes > kPhysBytes)
    return -1;
  if (!EnsureReady())
    return -1;
  // PhysicalOf, as draw.cpp spells it for the cards.
  const uintptr_t addr = reinterpret_cast<uintptr_t>(data);
  const uintptr_t raw = reinterpret_cast<uintptr_t>(g_raw);
  uint32_t phys;
  if (addr >= raw && addr - raw < kPhysBytes) {
    phys = uint32_t(addr - raw);
  } else {
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_membase);
    if (addr < base || addr - base >= 0x100000000ull)
      return -1;
    const uint32_t va = uint32_t(addr - base);
    if (va >= 0xA0000000u)
      phys = (va & 0x1FFFFFFFu) + (va >= 0xE0000000u ? 0x1000u : 0u);
    else if (va >= 0x7F000000u && va < 0x80000000u)
      phys = va - 0x7F000000u;
    else
      return -1;
  }
  const Range range{phys, uint32_t(bytes)};
  return BeforeRanges(&range, 1, kind, 0);
#endif
}

void After(int token, uint64_t hash) {
  if (token < 0 || token >= 8)
    return;
  Pending &p = g_pending[token];
  if (!p.active)
    return;
  p.active = false;
  auto it = g_entries.find(p.map_key);
  if (it == g_entries.end())
    return;
  Entry &e = it->second;
  ++g_checks[p.kind];
  if (!p.seen_before) {
    ++g_first_sight[p.kind];
  } else if (hash != e.last_hash) {
    if (p.dirty) {
      ++g_changed_dirty[p.kind];
    } else {
      ++g_misses[p.kind];
      if (g_miss_logged < 32) {
        ++g_miss_logged;
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[ww-census] MISS kind %u phys %08X size %u: hash "
                      "changed under a clean watch (alias/DMA/host writer)",
                      p.kind, p.phys, p.size);
        TW2_PortLog(line);
      }
    }
  } else if (p.dirty) {
    ++g_false_dirty[p.kind];
  }
  e.last_hash = hash;
  e.seen = true;
  if ((g_checks[0] + g_checks[1]) % 20000 == 0)
    LogTotals();
}

}  // namespace tw2ww
