// tw2de (2026-12-10): which guest function the main thread is inside when the log goes quiet.
//
// His v79 log (12:16) ends with the guest burning 95% of a core in the main thread for ninety seconds: no waits, no
// kernel calls after the pack0.dzip read, and not one probe entered. The probes only cover the D3D functions, so a
// spin inside game code is invisible to them, and the log cannot say where the spin is.
//
// Guest registers are memory-backed, not host registers: the generated code writes ctx.r1 and ctx.lr in the context
// struct itself (a prologue does `stwu r1,-112(r1)` and `ctx.r1.u32 = ea`, and every call writes `ctx.lr`). So
// another thread can read them. This samples the main guest thread's lr, r1 and r3 every 100 ms, counts how often
// lr repeats, and walks the guest frame chain for the return addresses of the callers. Each guest address is named
// by the recompiled function that contains it, from the sorted table in tw2_guest_function_starts.cpp.
//
// His v80 log (15:12) pinned the spin to the return address 0x82F88F30, which is the call at sub_82F88EB0+0x2C: that
// function is a text-asset loader (ask the stream for its size, allocate size+1, read into it, strip a BOM, convert),
// and the call it is inside is the stream's virtual Read. lr never moves again, so the loop is inside that virtual
// method and it makes no calls of its own. A virtual method reached through a vtable has no name until we read the
// object, so when lr stops moving this also prints the object's vtable and its first eight entries: slot 1 is the
// method that is spinning, and the vtable names the class.
//
// What this cannot say: the function the thread is in when it is not making a call. lr then holds the return
// address of the last call that function made, so the line names that function and its callers; the callee is the
// bl target just before that return address, which is read out of the image afterwards.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ucontext.h>

#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>

#include <rex/ppc/context.h>

#include "tw2_log.h"

extern "C" const uint32_t TW2_GuestFunctionStarts[];
extern "C" const uint32_t TW2_GuestFunctionStartCount;

namespace {

constexpr uint32_t kCodeLow = 0x82340000u;      // the image's code range, from the boot log
constexpr uint32_t kCodeHigh = 0x833C4CECu;
constexpr uint32_t kArenaLimit = 0xF0000000u;   // the guest arena is 4 GB; keep every read well inside it
constexpr uint32_t kFrameScan = 0x40u;          // the words of a frame that can hold a saved lr
constexpr int kFrameMax = 10;
constexpr int kDistinctMax = 8;
constexpr int kChainMax = 6;
constexpr int kNameLen = 28;
constexpr int kSpinSamples = 50;                // lr unchanged this long is a spin, not a call

std::atomic<int> g_started{0};
std::atomic<unsigned long long> g_samples{0};
// tw2de (2026-12-12, v103): what the guest does in the second after the device-creation call returns. The sample loop
// already reads the guest lr every 100 ms; this takes sixty samples at 15 ms once that call has come back and keeps the
// lr values in the order they first appear, which is the guest's own sequence of call sites.
extern "C" unsigned long long TW2_DeviceCallReturned();
static char g_after_d3d[420] = "after the d3d call: has not returned yet";
static std::atomic<int> g_after_d3d_done{0};
std::atomic<unsigned long long> g_same_lr{0};
// tw2de (2026-12-11, v99): how far the last sampler iteration got, and how many frame slots the walk refused to read.
// A sampler that stops at stage 1 or 2 is stuck in the walk, and a skip count that climbs says the walk keeps meeting
// the top of the stack. Both used to be invisible: the thread was simply silent.
std::atomic<int> g_stage{0};
std::atomic<unsigned long long> g_skipped{0};
// tw2de (v85): the last indirect target the generated code asked the dispatcher for, straight off the context.
std::atomic<uint32_t> g_last_indirect_target{0};

std::mutex g_line_lock;
char g_line[2000] = {0};
// tw2de (2026-12-11, v96): the guest return chain, kept apart from the rest so a long chain cannot push the registers
// or the cycle out of the line.
char g_chain_line[800] = {0};
// tw2de (2026-12-11, v97): the newest stack pointer and memory base, so the stack words can be read later without
// touching the context from another thread.
std::atomic<uint32_t> g_last_r1{0};
// work819: written by the sampler, read by ticker/heartbeat threads: atomic, not a plain pointer.
std::atomic<const uint8_t*> g_last_membase{nullptr};

inline uint32_t ReadBe32(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
// tw2de (2026-12-10, v83): the object dump and the pointer verdict live on their own line. In the v82 log the
// frame chain had grown long enough to fill the heartbeat line, so the dump was cut off before it printed and the
// run said nothing about the object the loop runs on. A line of its own cannot be cut by anything in front of it.
char g_detail[1400] = {0};

// Names a guest address by the recompiled function that contains it: the largest start at or below it.
void FormatAddr(char* out, size_t cap, uint32_t addr) {
  uint32_t lo = 0;
  uint32_t hi = TW2_GuestFunctionStartCount;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    if (TW2_GuestFunctionStarts[mid] <= addr) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == 0) {
    std::snprintf(out, cap, "0x%08X", addr);
    return;
  }
  const uint32_t start = TW2_GuestFunctionStarts[lo - 1];
  std::snprintf(out, cap, "sub_%08X+0x%X", start, addr - start);
}

void Append(char* buf, size_t cap, const char* text) {
  std::strncat(buf, text, cap - std::strlen(buf) - 1);
}

// Guest memory holds PowerPC words in big-endian order: the generated code reads and writes it through
// REX_LOAD_U32/REX_STORE_U32, which byte-swap on every access. A plain memcpy here read them little-endian,
// so every address this sampler printed (the vtable and its slots in v81, the return addresses on the frame
// chain) came out byte-reversed and failed the range checks. Same order as Tw2GuardGuestWord in
// src/tw2_indirect_guard.cpp.
uint32_t GuestWord(const uint8_t* membase, uint32_t addr) {
  const uint8_t* p = membase + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

// tw2de (2026-12-11, v99): no guest read in this file happens without the kernel saying the page is mapped.
//
// v96, v97 and v98 all lost the sampler the same way. The frame walk follows the guest's own frame chain, that chain
// ends at the thread's initial stack pointer, and the page above a guest stack is not committed: in the v98 log the
// sampler's r1 is 0x7008F600 and the address it faulted on is 0x70090000, exactly one page up. An unhandled guest
// fault in this runtime is not skipped, it is re-executed, so the sampler thread spent the rest of the run re-running
// that one load (729,054 of them in the v98 log) and never published a second sample. A read that is proven mapped
// cannot do that, so every read below asks /proc/self/maps first.
struct HostRange {
  uintptr_t lo;
  uintptr_t hi;
};

int SnapshotReadable(uintptr_t want_lo, uintptr_t want_hi, HostRange* out, int cap) {
  FILE* maps = ::fopen("/proc/self/maps", "r");
  if (maps == nullptr) {
    return 0;
  }
  int n = 0;
  char line[512];
  while (::fgets(line, sizeof(line), maps) != nullptr) {
    unsigned long long start = 0;
    unsigned long long end = 0;
    char perms[8] = {0};
    if (::sscanf(line, "%llx-%llx %7s", &start, &end, perms) != 3) {
      continue;
    }
    if (perms[0] != 'r' || start >= want_hi || end <= want_lo) {
      continue;
    }
    if (n < cap) {
      out[n].lo = static_cast<uintptr_t>(start);
      out[n].hi = static_cast<uintptr_t>(end);
      ++n;
    }
  }
  ::fclose(maps);
  return n;
}

bool RangeReadable(const HostRange* r, int n, uintptr_t addr, uint32_t len) {
  const uintptr_t end = addr + len;
  for (int i = 0; i < n; ++i) {
    if (addr >= r[i].lo && end <= r[i].hi) {
      return true;
    }
  }
  return false;
}

// One checked word, for the callers that read a handful of scattered addresses rather than a frame window.
bool GuestWordChecked(const uint8_t* membase, uint32_t addr, uint32_t* out) {
  if (membase == nullptr) {
    return false;
  }
  HostRange r[8];
  const uintptr_t host = reinterpret_cast<uintptr_t>(membase) + addr;
  const int n = SnapshotReadable(host, host + 4, r, 8);
  if (!RangeReadable(r, n, host, 4)) {
    return false;
  }
  *out = GuestWord(membase, addr);
  return true;
}

// tw2de (2026-12-25, 593): name the callee of a branch, from the image's own bytes.
//
// A thread dump gives a guest lr, and an lr is a RETURN address: the branch that got there is at lr - 4, and a PPC bl
// encodes its target arithmetically - opcode 18, the displacement in the low 26 bits, shifted left 2, added to the
// branch's own address unless AA is set. Reading those two words turns "lr 0x82D102E8, unknown" into the address of
// the function the thread is actually inside, and the word AT the lr corroborates it: after a call the next
// instruction is ordinarily not a branch.
//
// The target is printed only when every check holds - opcode 18, LK set (an lr came from a call, not a plain branch),
// and the decoded target inside the module's code range. Anything else prints the raw word and its opcode with NO
// target: a plausible-looking wrong address is worse than no address.
//
// Read-only and cheap enough for a dump that may repeat: no writes, no allocation, one line per distinct lr, at most
// 64 of them, then one line saying so. An address outside the image is named as such, once, and never read.
// Returns nullptr when there is nothing new to say, so a caller can print unconditionally.
extern "C" const char* TW2_DecodeGuestLr(uint32_t lr) {
  // The module's own code range, as the loader maps it (Muse: 0x82340000-0x833C4CEC, and nothing writes there).
  constexpr uint32_t kImageLow = 0x82340000u;
  constexpr uint32_t kImageHigh = 0x833C4CECu;
  thread_local char line[240];  // work819: returned to caller, lock released first
  static uint32_t seen[64];
  static int seen_count = 0;
  static bool overflow_said = false;
  static std::mutex lock;
  std::lock_guard<std::mutex> guard(lock);
  const uint8_t* membase = g_last_membase.load(std::memory_order_acquire);
  if (membase == nullptr) {
    std::snprintf(line, sizeof(line), "lr 0x%08X: no guest arena yet", lr);
    return line;  // not remembered: the sampler may not have started yet, and this one is worth repeating
  }
  for (int i = 0; i < seen_count; ++i) {
    if (seen[i] == lr) {
      return nullptr;  // already named
    }
  }
  if (seen_count >= 64) {
    if (!overflow_said) {
      overflow_said = true;
      std::snprintf(line, sizeof(line), "branch decoder: 64 distinct lr values named, further ones are not decoded");
      return line;
    }
    return nullptr;
  }
  const uint32_t at = lr - 4u;
  uint32_t call_word = 0;
  uint32_t next_word = 0;
  const bool call_read = GuestWordChecked(membase, at, &call_word);
  const bool next_read = GuestWordChecked(membase, lr, &next_word);
  seen[seen_count++] = lr;
  char next_text[64];
  if (next_read) {
    std::snprintf(next_text, sizeof(next_text), "word at lr 0x%08X (opcode %u)", next_word, next_word >> 26);
  } else {
    std::snprintf(next_text, sizeof(next_text), "word at lr not readable");
  }
  if (!call_read) {
    std::snprintf(line, sizeof(line), "lr 0x%08X: 0x%08X is outside the guest image, not read | %s", lr, at,
                  next_text);
    return line;
  }
  const uint32_t opcode = call_word >> 26;
  const bool absolute = ((call_word >> 1) & 1u) != 0;
  const bool link = (call_word & 1u) != 0;
  int32_t displacement = static_cast<int32_t>(call_word & 0x03FFFFFCu);
  if ((displacement & 0x02000000) != 0) {
    displacement -= 0x04000000;  // the 26-bit field is signed
  }
  const uint32_t target = (absolute ? 0u : at) + static_cast<uint32_t>(displacement);
  const bool in_image = target >= kImageLow && target <= kImageHigh;
  if (opcode == 18u && link && in_image) {
    const bool corroborates = next_read && (next_word >> 26) != 18u;
    std::snprintf(line, sizeof(line), "lr 0x%08X: 0x%08X bl -> 0x%08X (in image) | %s %s", lr, at, target, next_text,
                  corroborates ? "(pair corroborates)" : "(check by hand)");
    return line;
  }
  // Not a call we trust: the raw word, its opcode, and no target at all.
  std::snprintf(line, sizeof(line), "lr 0x%08X: 0x%08X word 0x%08X (opcode %u%s%s, %s) | %s", lr, at, call_word,
                opcode, absolute ? " aa" : "", link ? " lk" : "",
                opcode != 18u ? "not a branch" : (link ? "target outside the image" : "a plain branch, not a call"),
                next_text);
  return line;
}

// tw2de (2026-12-25, 596): the code window, and the comparison inside it.
//
// The decoder says which function a stuck thread is inside; it cannot say what that function is waiting for. This dumps
// from the FUNCTION START (the table below holds every recompiled start), not from the call target - a window that
// begins mid-function hides the setup and the arguments - and then prints the comparison: any andi./andis. in the
// window with the mask each applies, the first backward branch (the loop) with the words around it, and the thread's
// r3 and r4 on the first line so a mask held in a register sits next to the instructions that use it. A loop condition
// we can read is a fix; a loop body alone is only a clue.
//
// Read-only, at most 0x200 bytes scanned, no allocation, once per distinct lr, 64 cap.
extern "C" const uint32_t TW2_GuestFunctionStarts[];
extern "C" const uint32_t TW2_GuestFunctionStartCount;

namespace {
// The last recompiled function start at or below 'at' (the table is sorted ascending).
uint32_t NearestFunctionStart(uint32_t at) {
  const uint32_t n = TW2_GuestFunctionStartCount;
  uint32_t lo = 0, hi = n;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2u;
    if (TW2_GuestFunctionStarts[mid] <= at) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  return lo == 0u ? at : TW2_GuestFunctionStarts[lo - 1u];
}
}  // namespace

extern "C" void TW2_DumpCodeWindow(uint32_t lr, const uint32_t* gpr) {
  constexpr uint32_t kImageLow = 0x82340000u;
  constexpr uint32_t kImageHigh = 0x833C4CECu;
  constexpr uint32_t kScanBytes = 0x200u;
  // 594: cap raised and slots are spent only on windows actually dumped (below); a repeat gate
  // (same lr on 2 ticker passes) keeps boot/menu churn from spending the cap before a freeze.
  static uint32_t seen[128];
  static int seen_count = 0;
  static uint32_t pending[512];
  static int pending_count = 0;
  static int pending_next = 0;
  static bool overflow_said = false;
  static std::mutex lock;
  std::lock_guard<std::mutex> guard(lock);
  const uint8_t* membase = g_last_membase.load(std::memory_order_acquire);
  if (membase == nullptr) {
    return;
  }
  for (int i = 0; i < seen_count; ++i) {
    if (seen[i] == lr) {
      return;
    }
  }
  const uint32_t call_at = lr - 4u;
  uint32_t call_word = 0;
  if (!GuestWordChecked(membase, call_at, &call_word)) {
    return;
  }
  if ((call_word >> 26) != 18u || (call_word & 1u) == 0u) {
    return;  // not a call: no window, and no cap slot spent (594)
  }
  const bool call_absolute = ((call_word >> 1) & 1u) != 0;
  int32_t call_disp = static_cast<int32_t>(call_word & 0x03FFFFFCu);
  if ((call_disp & 0x02000000) != 0) {
    call_disp -= 0x04000000;
  }
  const uint32_t entry = (call_absolute ? 0u : call_at) + static_cast<uint32_t>(call_disp);
  if (entry < kImageLow || entry > kImageHigh || entry >= 0x833BF000u) {
    return;  // import thunk etc.: no cap slot spent (594; 595: thunk range excluded)
  }
  // 595 (audit E, flicker): dump only an lr seen on 3 ticker passes (~10-15 s
  // stuck), not 2: menu/boot churn no longer spends log flushes, a real
  // freeze still dumps. pending[] holds the lr, pending_hits[] its sightings.
  static uint8_t pending_hits[512];
  for (int i = 0; i < pending_count; ++i) {
    if (pending[i] == lr) {
      if (++pending_hits[i] < 3) return;
      break;
    }
    if (i == pending_count - 1) {
      pending[pending_next] = lr;  // ring: boot churn cannot lock out a later stuck lr
      pending_hits[pending_next] = 1;
      pending_next = (pending_next + 1) % 512;
      if (pending_count < 512) ++pending_count;
      return;
    }
  }
  if (pending_count == 0) {
    pending[pending_next] = lr;
    pending_hits[pending_next] = 1;
    pending_next = (pending_next + 1) % 512;
    pending_count = 1;
    return;
  }
  if (seen_count >= 128) {
    if (!overflow_said) {
      overflow_said = true;
      TW2_PortLog("code window: 128-window cap reached, further stuck lrs not dumped");
    }
    return;
  }
  seen[seen_count++] = lr;
  const uint32_t start = NearestFunctionStart(entry);
  char line[400];
  // Scan from the function start through 0x200 past the entered callee (capped), so a loop
  // deep in a large function is visible (594).
  const uint32_t limit = std::min(kImageHigh, std::min(start + 0x600u, std::max(start, entry) + kScanBytes));
  {
    int used = std::snprintf(line, sizeof(line),
                             "code 0x%08X start (call at 0x%08X -> 0x%08X): r3 0x%08X r4 0x%08X |", start, call_at,
                             entry, gpr != nullptr ? gpr[3] : 0, gpr != nullptr ? gpr[4] : 0);
    for (int i = 0; i < 16 && used > 0 && size_t(used) < sizeof(line) - 12; ++i) {
      uint32_t w = 0;
      if (!GuestWordChecked(membase, start + uint32_t(i) * 4u, &w)) {
        break;
      }
      used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X", w);
    }
    TW2_PortLog(line);
  }
  {
    int printed = 0;
    for (uint32_t at = start; at + 4u <= limit && printed < 6; at += 4u) {
      uint32_t w = 0;
      if (!GuestWordChecked(membase, at, &w)) {
        break;
      }
      const uint32_t op = w >> 26;
      if (op == 29u || op == 28u) {
        const uint32_t mask = op == 29u ? ((w & 0xFFFFu) << 16) : (w & 0xFFFFu);
        std::snprintf(line, sizeof(line), "code 0x%08X: %s at +0x%X applies mask 0x%08X", start,
                      op == 29u ? "andis." : "andi.", at - start, mask);
        TW2_PortLog(line);
        ++printed;
      }
    }
  }
  {
    for (uint32_t at = start; at + 4u <= limit; at += 4u) {
      uint32_t w = 0;
      if (!GuestWordChecked(membase, at, &w)) {
        break;
      }
      const uint32_t bop = w >> 26;
      if (bop != 18u && bop != 16u) {  // 594: spin loops close with bc (op 16), not only b/bl
        continue;
      }
      const bool absolute = ((w >> 1) & 1u) != 0;
      int32_t disp;
      if (bop == 18u) {
        disp = static_cast<int32_t>(w & 0x03FFFFFCu);
        if ((disp & 0x02000000) != 0) disp -= 0x04000000;
      } else {
        disp = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFCu));
      }
      const uint32_t target = (absolute ? 0u : at) + static_cast<uint32_t>(disp);
      if (target >= at || target < kImageLow) {
        continue;  // not a backward branch
      }
      int used = std::snprintf(line, sizeof(line), "code 0x%08X: loop at 0x%08X (word %08X) back to 0x%08X |",
                               start, at, w, target);
      const uint32_t from = at >= 28u ? at - 28u : start;
      for (uint32_t w_at = from; used > 0 && size_t(used) < sizeof(line) - 12 && w_at <= at + 32u; w_at += 4u) {
        uint32_t ww = 0;
        if (!GuestWordChecked(membase, w_at, &ww)) {
          break;
        }
        used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X", ww);
      }
      TW2_PortLog(line);
      break;
    }
  }
  // 597 (Instinct seq305, cdae38a hunks, ported; non-duplicate vs 594/596
  // window): per-load EA/value + register provenance. DecodeLoad covers
  // lwz/lbz/lhz/ld + lwzx/lbzx (update forms/lha/lhzx/ldx omitted per
  // seq305 -- none appear in the freeze window). ReadWord here is
  // GuestWordChecked (big-endian, /proc/self/maps-gated). Scan window:
  // Instinct scanned [start, start+0x200); when the entered callee sits
  // deeper than that in a large function, scan from the entry instead so
  // the loads that matter are not missed. Capped lines, once per stuck lr.
  {
    struct LoadInfo {
      const char* name;
      int rt;
      int ra;
      int rb;  // -1 for D-form (16-bit displacement)
      int32_t disp;
    };
    auto decode_load = [](uint32_t w, LoadInfo* out) -> bool {
      const uint32_t op = w >> 26;
      const int rt = static_cast<int>((w >> 21) & 0x1Fu);
      const int ra = static_cast<int>((w >> 16) & 0x1Fu);
      const int32_t disp = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu));
      switch (op) {
        case 32: out->name = "lwz"; break;
        case 34: out->name = "lbz"; break;
        case 40: out->name = "lhz"; break;
        case 58: out->name = "ld"; break;
        case 31: {
          const uint32_t xo = (w >> 1) & 0x3FFu;
          if (xo == 23u) {
            out->name = "lwzx";
          } else if (xo == 87u) {
            out->name = "lbzx";
          } else {
            return false;
          }
          out->rt = rt;
          out->ra = ra;
          out->rb = static_cast<int>((w >> 11) & 0x1Fu);
          out->disp = 0;
          return true;
        }
        default:
          return false;
      }
      out->rt = rt;
      out->ra = ra;
      out->rb = -1;
      out->disp = disp;
      return true;
    };
    constexpr int kLoadLines = 24;
    const uint32_t scan_from = (entry >= start && entry - start < 0x200u) ? start : entry;
    const uint32_t scan_limit = std::min(kImageHigh, std::min(limit, scan_from + 0x200u));
    uint32_t loaded_addr[16] = {0};
    uint32_t loaded_value[16] = {0};
    int loaded_reg[16] = {0};
    int nloaded = 0;
    int printed = 0;
    for (uint32_t at = scan_from; at + 4u <= scan_limit && printed < kLoadLines; at += 4u) {
      uint32_t w = 0;
      if (!GuestWordChecked(membase, at, &w)) {
        break;
      }
      LoadInfo li{};
      if (!decode_load(w, &li)) {
        continue;
      }
      if (gpr == nullptr || li.ra < 0) {
        continue;
      }
      uint32_t ea = static_cast<uint32_t>(li.disp);
      if (li.ra != 0) {
        ea += gpr[li.ra];
      }
      if (li.rb >= 0) {
        ea += gpr[li.rb];
      }
      uint32_t value = 0;
      if (!GuestWordChecked(membase, ea, &value)) {
        continue;
      }
      const bool is_held = (gpr[li.rt] == value);
      std::snprintf(line, sizeof(line), "code 0x%08X: %s at +0x%X r%d <- [0x%08X] = 0x%08X%s", start, li.name,
                    at - start, li.rt, ea, value, is_held ? " (still in that register)" : "");
      TW2_PortLog(line);
      ++printed;
      if (nloaded < 16) {
        loaded_addr[nloaded] = ea;
        loaded_value[nloaded] = value;
        loaded_reg[nloaded] = li.rt;
        ++nloaded;
      }
    }
    for (int r = 0; r < 32 && gpr != nullptr; ++r) {
      const uint32_t v = gpr[r];
      if (v == 0) {
        continue;
      }
      for (int k = 0; k < nloaded; ++k) {
        if (loaded_value[k] == v) {
          std::snprintf(line, sizeof(line), "code 0x%08X: r%d holds 0x%08X, read from guest 0x%08X (load into r%d)",
                        start, r, v, loaded_addr[k], loaded_reg[k]);
          TW2_PortLog(line);
          break;
        }
      }
    }
  }
}

// tw2de (2026-12-11, v99): our own kernel thread id. The v98 log names the thread that was faulting (0x1AD3) and we
// could not say which of our threads that was, so every thread this port starts now says its own id in the log.
int SelfTid() { return static_cast<int>(::syscall(SYS_gettid)); }

// Walks the frame chain the guest's own prologues build: `stwu r1,-N(r1)` stores the caller's stack pointer at the
// new frame's first word, and the prologue's register saves put the caller's lr a little above it. v99 checks every
// word it reads against /proc/self/maps first: the chain legitimately ends at the thread's initial stack pointer, and
// the page above that is not committed, which is the read that used to leave the sampler re-running one load forever.
void WalkFrames(const uint8_t* membase, uint32_t r1, char chain[][kNameLen], int* chain_n) {
  *chain_n = 0;
  const uintptr_t base_host = reinterpret_cast<uintptr_t>(membase);
  uint32_t sp = r1;
  for (int frame = 0; frame < kFrameMax && *chain_n < kChainMax; ++frame) {
    // v99: one snapshot per frame, covering the words that frame can hold. A frame close enough to the top of the
    // committed stack has part of that window outside it, and that is the read that killed the sampler in v96 to v98,
    // so every word is checked and the walk stops at the first one that is not mapped instead of faulting on it.
    HostRange ranges[8];
    const int n = SnapshotReadable(base_host + sp, base_host + sp + kFrameScan, ranges, 8);
    bool stopped = false;
    for (uint32_t off = 0; off < kFrameScan && *chain_n < kChainMax; off += 4) {
      if (!RangeReadable(ranges, n, base_host + sp + off, 4)) {
        g_skipped.fetch_add(1, std::memory_order_relaxed);
        stopped = true;
        break;
      }
      const uint32_t word = GuestWord(membase, sp + off);
      if (word < kCodeLow || word >= kCodeHigh) {
        continue;
      }
      char one[kNameLen];
      FormatAddr(one, sizeof(one), word);
      if (*chain_n > 0 && std::strcmp(chain[*chain_n - 1], one) == 0) {
        continue;
      }
      std::memcpy(chain[*chain_n], one, sizeof(one));
      ++*chain_n;
    }
    if (stopped) {
      return;
    }
    if (!RangeReadable(ranges, n, base_host + sp, 4)) {
      g_skipped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    const uint32_t next = GuestWord(membase, sp);
    if (next <= sp || next >= kArenaLimit) {
      break;
    }
    // v99: the next frame pointer is checked before the walk enters it. This is the link that used to run one page
    // past the top of the stack.
    HostRange next_ranges[4];
    const int nn = SnapshotReadable(base_host + next, base_host + next + 4, next_ranges, 4);
    if (!RangeReadable(next_ranges, nn, base_host + next, 4)) {
      g_skipped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    sp = next;
  }
}

// One object: its vtable word and the first nslots entries of that table, each named.
void DescribeVtable(const uint8_t* membase, uint32_t object, int nslots, char* out, size_t cap) {
  uint32_t vtable = 0;
  if (!GuestWordChecked(membase, object, &vtable)) {
    std::snprintf(out, cap, "object 0x%08X is not in mapped memory", object);
    return;
  }
  if (vtable < 0x1000u || vtable >= kArenaLimit) {
    std::snprintf(out, cap, "object 0x%08X has no vtable (0x%08X)", object, vtable);
    return;
  }
  int used = std::snprintf(out, cap, "object 0x%08X vtable 0x%08X:", object, vtable);
  for (int i = 0; i < nslots && used > 0 && static_cast<size_t>(used) < cap; ++i) {
    uint32_t slot = 0;
    char one[kNameLen];
    if (GuestWordChecked(membase, vtable + uint32_t(i) * 4, &slot)) {
      FormatAddr(one, sizeof(one), slot);
    } else {
      std::snprintf(one, sizeof(one), "unmapped");
    }
    used += std::snprintf(out + used, cap - static_cast<size_t>(used), " [%d]%s", i, one);
  }
}

// The object a virtual call was made on, and the table it points at. Slot 1 of a stream is the method that reads,
// which is the one holding the thread when lr stops moving.
//
// tw2de (2026-12-10, v82): the object this names is a stream *slice*: its Read/Tell/Size/Seek are all pure
// forwarders to the stream it holds at +12 (Seek adds the base offset at +124), so slot 1 of THIS object names a
// function that only jumps. The loop is one level down, in that inner stream, so this follows +12 once and prints
// the inner object's table too, along with the base offset. The inner object's words after the vtable are printed
// as well: for a stream they hold its position and size, which is what a copy or decompress loop is driven by.
void DescribeObject(const uint8_t* membase, uint32_t object, char* out, size_t cap) {
  out[0] = 0;
  if (object < 0x1000u || object >= kArenaLimit) {
    return;
  }
  DescribeVtable(membase, object, 16, out, cap);
  uint32_t inner = 0;
  uint32_t base = 0;
  if (!GuestWordChecked(membase, object + 12, &inner) || !GuestWordChecked(membase, object + 124, &base)) {
    size_t used = std::strlen(out);
    if (used + 48 < cap) {
      std::snprintf(out + used, cap - used, " | object words past 0x%08X are not mapped", object + 12);
    }
    return;
  }
  size_t used = std::strlen(out);
  if (used + 64 < cap) {
    used += static_cast<size_t>(std::snprintf(out + used, cap - used, " | base +0x%X | inner 0x%08X", base, inner));
  }
  if (inner >= 0x1000u && inner < kArenaLimit && used + 64 < cap) {
    char inner_text[400];
    DescribeVtable(membase, inner, 8, inner_text, sizeof(inner_text));
    used += static_cast<size_t>(std::snprintf(out + used, cap - used, " | %s", inner_text));
    char words[220];
    int w = std::snprintf(words, sizeof(words), "inner words:");
    for (int i = 0; i < 12 && w > 0 && static_cast<size_t>(w) < sizeof(words); ++i) {
      uint32_t word = 0;
      if (GuestWordChecked(membase, inner + uint32_t(i) * 4, &word)) {
        w += std::snprintf(words + w, sizeof(words) - static_cast<size_t>(w), " %08X", word);
      } else {
        w += std::snprintf(words + w, sizeof(words) - static_cast<size_t>(w), " unmapped");
        break;
      }
    }
    if (used + 8 < cap) {
      std::snprintf(out + used, cap - used, " | %s", words);
    }
  }
}

// tw2de (2026-12-10, v82): a loop that copies or decompresses advances its pointers; a guest spinlock on a word does
// not. Sampling the pointer registers apart tells the two apart, which is the difference between fixing the file
// layer and fixing the plumbing, so the line says which one it is instead of leaving it to the next build.
constexpr int kPointerRegs = 7;  // r4..r10
void TakePointers(const PPCContext& ctx, uint32_t out[kPointerRegs]) {
  out[0] = ctx.r4.u32;
  out[1] = ctx.r5.u32;
  out[2] = ctx.r6.u32;
  out[3] = ctx.r7.u32;
  out[4] = ctx.r8.u32;
  out[5] = ctx.r9.u32;
  out[6] = ctx.r10.u32;
}
int ComparePointers(const uint32_t a[kPointerRegs], const uint32_t b[kPointerRegs]) {
  int moved = 0;
  for (int i = 0; i < kPointerRegs; ++i) {
    if (a[i] != b[i]) {
      ++moved;
    }
  }
  return moved;
}

void SamplerLoop(void* ctx_ptr, const uint8_t* membase) {
  auto& ctx = *static_cast<PPCContext*>(ctx_ptr);
  TW2_LOG(ANDROID_LOG_INFO, "TW2GuestPc", "sampler: thread id %d, watching the guest context every 100 ms", SelfTid());
  uint32_t prev_lr = 0;
  uint32_t distinct[kDistinctMax] = {0};
  int ndistinct = 0;
  unsigned long long n = 0;
  unsigned long long same = 0;
  char chain[kChainMax][kNameLen] = {};
  int chain_n = 0;
  char object[900] = {0};
  uint32_t pointers_first[kPointerRegs] = {0};
  uint32_t pointers_now[kPointerRegs] = {0};
  int pointers_state = 0;  // 0 not taken, 1 taken, 2 compared
  char pointers_text[160] = {0};

  // tw2de (2026-12-15): the death trace. The 04:25 run ended four recompiler trap guards after sub_82A10E30 was entered,
  // and the sampler only speaks when it thinks the thread is stalled, so nothing named the instruction the guest was on
  // when it died. For the first six seconds every sample is written to the log: 60 lines of "pc/lr", cheap, and the last
  // one before a silent death is the guest's own account of where it was.
  const auto trace_until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
  int traced = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (traced >= 0 && std::chrono::steady_clock::now() < trace_until) {
      char lr_text[64];
      FormatAddr(lr_text, sizeof(lr_text), static_cast<uint32_t>(ctx.lr));
      TW2_LOG(ANDROID_LOG_INFO, "TW2GuestPc", "trace %d: lr %s r3 0x%08X r1 0x%08X", ++traced, lr_text,
              static_cast<uint32_t>(ctx.r3.u32), static_cast<uint32_t>(ctx.r1.u32));
    } else if (traced >= 0) {
      const int written = traced;
      traced = -1;  // the window is over; say so once and stay quiet
      TW2_LOG(ANDROID_LOG_INFO, "TW2GuestPc", "trace: %d samples written, the window is closed", written);
    }
    // tw2de (2026-12-12, v103): once, right after the device-creation call returns, take a dense sequence of the guest
    // lr. Consecutive distinct values are the call sites the guest moved through, in order, which is the only ordered
    // view available when the calls are compiled in rather than dispatched.
    if (g_after_d3d_done.load() == 0 && TW2_DeviceCallReturned() > 0) {
      g_after_d3d_done.store(1);
      uint32_t seq[16] = {0};
      int nseq = 0;
      for (int i = 0; i < 60; ++i) {
        const uint32_t here = static_cast<uint32_t>(ctx.lr);
        if (nseq == 0 || seq[nseq - 1] != here) {
          if (nseq < 16) seq[nseq++] = here;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }
      char text[420] = {0};
      Append(text, sizeof(text), "after the d3d call returned: 60 samples in 900 ms, guest lr in order:");
      char one[kNameLen];
      for (int i = 0; i < nseq; ++i) {
        FormatAddr(one, sizeof(one), seq[i]);
        Append(text, sizeof(text), " ");
        Append(text, sizeof(text), one);
      }
      if (nseq == 0) Append(text, sizeof(text), " none (the lr never changed)");
      if (nseq == 16) Append(text, sizeof(text), " ...(more)");
      std::lock_guard<std::mutex> guard(g_line_lock);
      std::snprintf(g_after_d3d, sizeof(g_after_d3d), "%s", text);
    }
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);
    const uint32_t r1 = ctx.r1.u32;
    g_last_r1.store(r1);
    g_last_membase.store(membase, std::memory_order_release);
    const uint32_t r3 = ctx.r3.u32;
    g_last_indirect_target.store(ctx.last_indirect_target);
    ++n;
    if (n > 1 && lr == prev_lr) {
      ++same;
    } else {
      // work933: 'same' is the consecutive-unchanged count the spin
      // tests below read (kSpinSamples: "lr unchanged this long is a
      // spin"). It never reset, so after 50 cumulative repeats spread
      // over a healthy run the sampler treated every later sample as
      // a spin: the object describe (a /proc/self/maps scan per word)
      // ran every 100 samples forever and the pointer verdict was
      // spent on a non-spin. A moved lr ends the episode.
      same = 0;
      pointers_state = 0;
      // work969: the object/pointer verdicts describe the spin that
      // just ended; left set, every later detail line republished
      // them as the current thread's state.
      object[0] = 0;
      pointers_text[0] = 0;
    }
    prev_lr = lr;

    bool seen = false;
    for (int i = 0; i < ndistinct; ++i) {
      if (distinct[i] == lr) {
        seen = true;
        break;
      }
    }
    if (!seen && ndistinct < kDistinctMax) {
      distinct[ndistinct++] = lr;
    }

    // The sample is published before the frame walk, not after it.
    //
    // tw2de (2026-12-11, v99): v96 to v98 published everything at the bottom of the loop with the frame walk above it.
    // When the walk faulted, the thread never came back, so the log said "no sample yet" for ninety seconds while the
    // sampler was in fact alive and stuck inside its own walk. The lr sample is the one thing we cannot afford to
    // lose, so it and the sample counter go in first; the stage counter says how far the rest of the iteration got.
    char lr_text[kNameLen];
    FormatAddr(lr_text, sizeof(lr_text), lr);
    char cycle[200] = {0};
    for (int i = 0; i < ndistinct && i < 3; ++i) {
      char one[kNameLen];
      FormatAddr(one, sizeof(one), distinct[i]);
      if (i != 0) {
        Append(cycle, sizeof(cycle), " ");
      }
      Append(cycle, sizeof(cycle), one);
    }
    {
      std::lock_guard<std::mutex> guard(g_line_lock);
      std::snprintf(g_line, sizeof(g_line),
                    "guest lr %s r1 0x%08X r3 0x%08X | %llu samples, lr unchanged %llu | cycle %s", lr_text, r1, r3,
                    n, same, cycle);
    }
    g_samples.store(n);
    g_same_lr.store(same);
    g_stage.store(1);

    // The frame walk reads a handful of words per frame, so it runs every 500 ms rather than on every sample.
    // work969: an out-of-range r1 left chain_n from an earlier walk,
    // republishing that stale chain as current every sample.
    if (r1 < 0x10000u || r1 >= kArenaLimit)
      chain_n = 0;
    if ((n % 5) == 1 && membase != nullptr && r1 >= 0x10000u && r1 < kArenaLimit) {
      g_stage.store(2);
      // v99: the mapped-range check is the guard; this recovery point is the second one, for the page that gets
      // released between the snapshot and the read. If this port's handler is the one installed for SIGSEGV the fault
      // comes back here as a skip instead of leaving the thread re-running the load; if the runtime owns the handler
      // it costs nothing.
      Tw2Log::Recovery rec;
      if (sigsetjmp(rec.jb, 1) == 0) {
        Tw2Log::Arm(&rec);
        WalkFrames(membase, r1, chain, &chain_n);
        Tw2Log::Disarm();
      } else {
        g_skipped.fetch_add(1, std::memory_order_relaxed);
        chain_n = 0;
      }
    }
    // Once lr has stopped moving, the object behind the last virtual call is what the loop is running on.
    if (same >= kSpinSamples && (n % 100) == 0 && membase != nullptr) {
      DescribeObject(membase, r3, object, sizeof(object));
    }
    // ...and whether the pointer registers move between two samples a second apart.
    if (same >= kSpinSamples) {
      if (pointers_state == 0) {
        TakePointers(ctx, pointers_first);
        pointers_state = 1;
      } else if (pointers_state == 1 && (n % 10) == 0) {
        TakePointers(ctx, pointers_now);
        const int moved = ComparePointers(pointers_first, pointers_now);
        std::snprintf(pointers_text, sizeof(pointers_text), "pointers %d/%d moved in 1 s (r4 %08X->%08X r5 %08X->%08X)",
                      moved, kPointerRegs, pointers_first[0], pointers_now[0], pointers_first[1], pointers_now[1]);
        pointers_state = 2;
      }
    }

    // tw2de (2026-12-11, v96): the return chain gets its own line; it is the only part that names the callers.
    char stack[700] = {0};
    for (int i = 0; i < chain_n; ++i) {
      if (i != 0) {
        Append(stack, sizeof(stack), " <- ");
      }
      Append(stack, sizeof(stack), chain[i]);
    }

    {
      // The object dump and the pointer verdict join the registers here, after the walk, so a walk that gives up
      // still leaves the lr sample above it in the log.
      if (object[0] != 0 || pointers_text[0] != 0) {
        char regs[200];
        std::snprintf(regs, sizeof(regs),
                      "regs r4 %08X r5 %08X r6 %08X r7 %08X r8 %08X r9 %08X r10 %08X r11 %08X r12 %08X",
                      ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32,
                      ctx.r11.u32, ctx.r12.u32);
        std::lock_guard<std::mutex> guard(g_line_lock);
        std::snprintf(g_detail, sizeof(g_detail), "%s%s%s%s%s", regs,
                      object[0] != 0 ? " | " : "", object,
                      pointers_text[0] != 0 ? " | " : "", pointers_text);
      }
      std::lock_guard<std::mutex> guard(g_line_lock);
      std::snprintf(g_chain_line, sizeof(g_chain_line), "%s",
                    stack[0] != 0 ? stack : "(no return address on the frame chain)");
    }
    g_stage.store(3);
  }
}

// ---------------------------------------------------------------------------------------------------
// tw2de (2026-12-10, v85): where the main guest thread is in HOST code.
//
// Everything this file printed before v85 is guest state: lr, r1, r3, the object. That says which guest call
// the thread is inside, and it has said the same thing for eight builds: lr on the return address of the
// stream's Size call, unchanged for the whole run. Guest state cannot say whether the thread is executing
// recompiled code, spinning inside the runtime's own dispatch, or parked in a lock it will never get, and
// those are three different bugs with three different fixes. The host program counter can say which.
//
// A thread's host registers cannot be read from outside. They can be captured from inside: send the thread a
// realtime signal and its handler is handed the interrupted register set in the ucontext. The handler copies
// four registers and nothing else, so it is safe to run wherever the thread happens to be; the frame chain is
// walked here, afterwards, under a recovery point, so one bad frame ends the walk instead of the process.

// work819 merged: handler writes these on the captured thread while the
// heartbeat polls/reads them; atomics + release seq bump publish the
// registers, and the tid names whose registers they are (a late signal
// from an earlier capture must not be read as this thread's).
std::atomic<unsigned> g_capture_seq{0};
std::atomic<int> g_capture_tid{0};
std::atomic<uint64_t> g_capture_pc{0};
std::atomic<uint64_t> g_capture_lr{0};
std::atomic<uint64_t> g_capture_sp{0};
std::atomic<uint64_t> g_capture_fp{0};

// A realtime signal nothing else in the process uses. SIGURG is out (the runtime uses it for thread
// suspension) and SIGQUIT is out (an ANR dump would run this handler instead).
int HostCaptureSignal() {
  static const int sig = SIGRTMIN + 4;
  return sig;
}

void HostCaptureHandler(int, siginfo_t*, void* raw) {
  auto* uc = static_cast<ucontext_t*>(raw);
  g_capture_pc.store(uc->uc_mcontext.pc, std::memory_order_relaxed);
  g_capture_lr.store(uc->uc_mcontext.regs[30], std::memory_order_relaxed);
  g_capture_sp.store(uc->uc_mcontext.sp, std::memory_order_relaxed);
  g_capture_fp.store(uc->uc_mcontext.regs[29], std::memory_order_relaxed);
  g_capture_tid.store(static_cast<int>(::syscall(SYS_gettid)), std::memory_order_relaxed);
  g_capture_seq.fetch_add(1, std::memory_order_release);  // publishes the stores above
}

bool InstallHostCapture() {
  // work819: two callers could both see state 0 and both sigaction (the loser
  // reinstalling over the winner); serialise the one-shot install.
  static std::mutex install_lock;
  std::lock_guard<std::mutex> guard(install_lock);
  static std::atomic<int> state{0};
  if (state.load() != 0) {
    return state.load() == 1;
  }
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = HostCaptureHandler;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  const bool ok = ::sigaction(HostCaptureSignal(), &sa, nullptr) == 0;
  state.store(ok ? 1 : 2);
  return ok;
}

// The entry-point thread names itself "Main XThread (F8000018)"; the kernel keeps the first fifteen characters,
// which is why the heartbeat shows 'Main XThread (F'. No public accessor exposes the host tid, so this reads it
// from /proc the same way the CPU sampler does.
int FindGuestMainTid(char* comm_out, size_t cap) {
  DIR* d = ::opendir("/proc/self/task");
  if (d == nullptr) {
    return -1;
  }
  int found = -1;
  while (struct dirent* e = ::readdir(d)) {
    if (e->d_name[0] == '.') {
      continue;
    }
    const int tid = std::atoi(e->d_name);
    if (tid <= 0) {
      continue;
    }
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    FILE* f = std::fopen(path, "r");
    if (f == nullptr) {
      continue;
    }
    char line[64] = {0};
    const char* got = std::fgets(line, sizeof(line), f);
    std::fclose(f);
    if (got == nullptr || std::strncmp(line, "Main XThread", 12) != 0) {
      continue;
    }
    size_t n = std::strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
      line[--n] = 0;
    }
    if (comm_out != nullptr) {
      std::snprintf(comm_out, cap, "%s", line);
    }
    found = tid;
    break;
  }
  ::closedir(d);
  return found;
}

// tw2de (2026-12-11, v96): every guest thread except the main one, by index, for a bounded dump. The dispatcher lock is
// a recursive mutex, so the thread parked in GetFunction is waiting on a *different* thread: naming the main thread's
// stack every two seconds has never been able to say who that is. This walks /proc/self/task so a caller can take one
// stack per thread and find the one that is inside the dispatcher and not coming out. Returns -1 when the list is
// exhausted; the order follows /proc and is not stable between calls, which is fine for a single bounded pass.
extern "C" int TW2_OtherGuestThreadTid(int index) {
  if (index < 0) {
    return -1;
  }
  const int main_tid = FindGuestMainTid(nullptr, 0);
  DIR* d = ::opendir("/proc/self/task");
  if (d == nullptr) {
    return -1;
  }
  int seen = 0;
  int found = -1;
  while (struct dirent* e = ::readdir(d)) {
    if (e->d_name[0] == '.') {
      continue;
    }
    const int tid = std::atoi(e->d_name);
    if (tid <= 0 || tid == main_tid || tid == ::getpid()) {
      continue;
    }
    if (seen == index) {
      found = tid;
      break;
    }
    ++seen;
  }
  ::closedir(d);
  return found;
}

// A host address, named by the module it lives in and its offset from that module's base. The offset is what
// matters: with the .so from the same run, every frame can be resolved afterwards without a debugger.
void FormatHost(uint64_t addr, char* out, size_t cap) {
  Dl_info info;
  if (addr != 0 && ::dladdr(reinterpret_cast<void*>(addr), &info) != 0 && info.dli_fname != nullptr) {
    const char* name = std::strrchr(info.dli_fname, '/');
    name = name != nullptr ? name + 1 : info.dli_fname;
    std::snprintf(out, cap, "%s+0x%llx", name, static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(info.dli_fbase)));
    return;
  }
  std::snprintf(out, cap, "0x%llx", static_cast<unsigned long long>(addr));
}

// The kernel's view of one thread: its state letter and the function it is parked in.
void ReadThreadState(int tid, char* out, size_t cap) {
  out[0] = 0;
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) {
    std::snprintf(out, cap, "gone");
    return;
  }
  char line[512] = {0};
  const char* got = std::fgets(line, sizeof(line), f);
  std::fclose(f);
  if (got == nullptr) {
    std::snprintf(out, cap, "unreadable");
    return;
  }
  const char* paren = std::strrchr(line, ')');
  char state = paren != nullptr && paren[1] == ' ' ? paren[2] : '?';
  char wchan[64] = {0};
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", tid);
  if (FILE* w = std::fopen(path, "r")) {
    if (std::fgets(wchan, sizeof(wchan), w) == nullptr) {
      wchan[0] = 0;
    }
    std::fclose(w);
  }
  size_t n = std::strlen(wchan);
  while (n > 0 && (wchan[n - 1] == '\n' || wchan[n - 1] == '\r')) {
    wchan[--n] = 0;
  }
  std::snprintf(out, cap, "state %c, wchan %s", state, wchan[0] != 0 ? wchan : "(none)");
}

}  // namespace

// ctx is the main guest thread's PPCContext (XThread::thread_state()->context()); membase is the guest arena's host
// base, so guest address G reads at membase + G.
extern "C" void TW2_GuestPcStart(void* ctx, const uint8_t* membase) {
  // work898: do not latch started on a start that cannot sample. A null
  // membase sampler publishes lr but can never walk/describe, and latching
  // blocked a later call with the real arena; a thread-creation failure
  // likewise left g_started=1 with no sampler and threw into the boot
  // thread. Latch only once the thread exists.
  if (ctx == nullptr || membase == nullptr) {
    return;
  }
  if (g_started.exchange(1) != 0) {
    return;
  }
  try {
    std::thread(SamplerLoop, ctx, membase).detach();
  } catch (...) {
    g_started.store(0);
  }
}

extern "C" int TW2_GuestPcStarted() { return g_started.load(); }

// tw2de (2026-12-11, v91): how many times the sampler loop has come round. The v90 log has no guest lr line at all for
// ninety seconds, so the sampler thread is not producing samples; this counter says whether it is dead, stuck, or just
// has nothing worth printing.
extern "C" unsigned long long TW2_GuestPcSamples() { return g_samples.load(); }

extern "C" const char* TW2_AfterD3dLine() {
  // work819: thread_local copy -- a shared static returned after unlocking was
  // overwritten by the next caller while the first still printed it.
  thread_local char copy[420];
  std::lock_guard<std::mutex> guard(g_line_lock);
  std::snprintf(copy, sizeof(copy), "%s", g_after_d3d);
  return copy;
}

// tw2de (2026-12-11, v99): how far the sampler's last iteration got. 0 nothing yet, 1 the lr sample is published,
// 2 the frame walk is running, 3 the iteration finished. A sampler parked at 1 or 2 is stuck in its own walk, which is
// what the v98 log could not say.
extern "C" const char* TW2_GuestPcStage() {
  switch (g_stage.load()) {
    case 0:
      return "0 (no iteration yet)";
    case 1:
      return "1 (sample published, walk not started)";
    case 2:
      return "2 (inside the frame walk)";
    default:
      return "3 (iteration finished)";
  }
}

// tw2de (2026-12-11, v99): frame slots the walk refused to read because the kernel does not have them mapped. A number
// that keeps climbing is a walk meeting the top of the stack on every pass: the same thing that used to be a dead
// thread, now a count.
extern "C" unsigned long long TW2_GuestPcSkipped() { return g_skipped.load(); }

// tw2de (2026-12-11, v99): this thread's kernel id, so a thread named in another log line can be matched to one of ours.
extern "C" int TW2_SelfTid() { return SelfTid(); }

extern "C" const char* TW2_GuestPcDetail() {
  if (g_started.load() == 0) {
    return "";
  }
  thread_local char copy[1400];
  std::lock_guard<std::mutex> guard(g_line_lock);
  std::snprintf(copy, sizeof(copy), "%s", g_detail);
  return copy;
}

// tw2de (2026-12-11, v97): the words at the guest stack pointer. When the guest spins inside one function the return
// chain stops changing and the registers stop telling us anything; the frame's own locals are what is left, and they say
// whether the loop is walking a buffer, waiting on a flag, or counting something down.
// tw2de (2026-12-11, v99): read through the mapped-range check, because this runs on the heartbeat thread and a bad r1
// would have killed that thread the same way the walk killed the sampler.
extern "C" const char* TW2_GuestStackWordsLine() {
  thread_local char out[320];  // work819
  const uint32_t r1 = g_last_r1.load();
  const uint8_t* base = g_last_membase.load(std::memory_order_acquire);
  if (r1 == 0 || base == nullptr) {
    return "guest stack words: no sample yet";
  }
  char text[240] = {0};
  int shown = 0;
  for (int i = 0; i < 8; ++i) {
    uint32_t word = 0;
    if (!GuestWordChecked(base, r1 + uint32_t(i) * 4, &word)) {
      Append(text, sizeof(text), shown ? " unmapped" : "unmapped");
      break;
    }
    char one[24];
    std::snprintf(one, sizeof(one), "%s%08X", i ? " " : "", word);
    Append(text, sizeof(text), one);
    ++shown;
  }
  std::snprintf(out, sizeof(out), "guest stack words at r1 0x%08X: %s", r1, text);
  return out;
}

// tw2de (2026-12-11, v100): the critical section the create hook's guest call releases, read the same safe way.
//
// v99's host captures put the main guest thread at RtlLeaveCriticalSection inside sub_82D1DC50, and the question left
// is whether the hook calls that function in a retry loop or the thread is stuck inside one call. The probe counters
// answer that; this line adds what the call points at, so a retry loop can be named by the field it re-reads instead of
// just by its repetition. Nothing here writes to the object.
extern "C" unsigned long long TW2_CsProbeCalls();
extern "C" unsigned long long TW2_CsCalleeCalls();
extern "C" uint32_t TW2_CsProbeReg(int i);

extern "C" unsigned long long TW2_CsEntryCalls();
extern "C" uint32_t TW2_CsEntryReg(int i);

extern "C" const char* TW2_CriticalSectionReport() {
  thread_local char out[900];  // work819: per-caller, not shared static
  const uint8_t* base = g_last_membase.load(std::memory_order_acquire);
  const unsigned long long entry = TW2_CsEntryCalls();
  const unsigned long long entered = TW2_CsProbeCalls();
  const unsigned long long callee = TW2_CsCalleeCalls();
  int used = std::snprintf(out, sizeof(out),
                           "critsec: sub_82D1DB08 entered %llu, sub_82D1DC50 %llu, sub_82D1D978 %llu | entry r3 %08X "
                           "r4 %08X r5 %08X r6 %08X",
                           entry, entered, callee, TW2_CsEntryReg(0), TW2_CsEntryReg(1), TW2_CsEntryReg(2),
                           TW2_CsEntryReg(3));
  // The words at the first three pointers of the guest call: whichever one is the critical section carries its owning
  // thread, its recursion count and its lock count in the first few words. Nothing here writes to the object.
  for (int i = 0; i < 3 && used > 0 && static_cast<size_t>(used) < sizeof(out); ++i) {
    const uint32_t ptr = i < 4 ? TW2_CsEntryReg(i) : 0u;
    if (base == nullptr || ptr < 0x1000u || ptr >= kArenaLimit) {
      continue;
    }
    char words[220] = {0};
    int shown = 0;
    for (int w = 0; w < 8; ++w) {
      uint32_t word = 0;
      if (!GuestWordChecked(base, ptr + uint32_t(w) * 4, &word)) {
        break;
      }
      char one[16];
      std::snprintf(one, sizeof(one), "%s%08X", w ? " " : "", word);
      Append(words, sizeof(words), one);
      ++shown;
    }
    used += std::snprintf(out + used, sizeof(out) - static_cast<size_t>(used), " | r%d 0x%08X: %s", i + 3, ptr,
                          shown > 0 ? words : "unmapped");
  }
  return out;
}

extern "C" const char* TW2_GuestStackChainLine() {
  // work819: copy under the lock; returning g_chain_line itself handed the
  // caller a buffer the sampler rewrites every 100 ms (torn log lines).
  thread_local char copy[800];
  std::lock_guard<std::mutex> guard(g_line_lock);
  std::snprintf(copy, sizeof(copy), "%s",
                g_chain_line[0] != 0 ? g_chain_line : "guest stack chain: no sample yet");
  return copy;
}

extern "C" const char* TW2_GuestPcLine() {
  if (g_started.load() == 0) {
    return "guest lr: sampler not started (no guest thread context)";
  }
  thread_local char copy[2000];
  std::lock_guard<std::mutex> guard(g_line_lock);
  std::snprintf(copy, sizeof(copy), "%s", g_line[0] != 0 ? g_line : "guest lr: no sample yet");
  return copy;
}

// What the dispatch table answers for the two addresses the stall sits between, and the last indirect target the
// generated code asked for. An empty slot and a registered one are the difference between a call that never
// happened and a call that ran the wrong code.
// tw2de (2026-12-11, v88): this query must never run on the heartbeat thread again. GetFunction takes the
// dispatcher's lock, the stalled guest thread is holding that lock, and v85 and v87 both came back with no recap
// line and no backtrace at all because the heartbeat thread blocked in here at t=2s: it never reached the t=4s
// backtrace, and the sampler stopped sampling. The question is asked on its own one-shot thread now, and the caller
// only ever reads an answer that is already finished.
extern "C" void* TW2_FunctionDispatcher();  // src/rex_boot.cpp: the runtime's dispatcher, read with its own layout

extern "C" const char* TW2_GuestPcDispatchReport() {
  static std::mutex answer_lock;
  static char buf[420] = "dispatch: no answer yet";
  static std::atomic<int> state{0};  // 0 not started, 1 in flight, 2 answered
  if (state.load() == 0) {
    int expected = 0;
    if (state.compare_exchange_strong(expected, 1)) {
      try {
      std::thread([] {
        TW2_LOG(ANDROID_LOG_INFO, "TW2GuestPc", "dispatch query: thread id %d", SelfTid());
        // tw2de (2026-12-16): the dispatcher comes from src/rex_boot.cpp, the translation unit that shares the runtime
        // library's rex::Runtime layout. Reading it here (the pinned codegen SDK's layout) returned a different member
        // of the Runtime - a pointer that is not a dispatcher - and GetFunction on it locked that object's +0xa8, which
        // is what aborted the 22:0x and 23:0x runs at t=2s with bionic's destroyed-mutex check.
        auto* dispatcher = static_cast<rex::runtime::FunctionDispatcher*>(TW2_FunctionDispatcher());
        const char* slice = "no dispatcher";
        const char* inner = "no dispatcher";
        if (dispatcher != nullptr) {
          slice = dispatcher->GetFunction(0x82F71680u) != nullptr ? "registered" : "EMPTY";
          inner = dispatcher->GetFunction(0x82472828u) != nullptr ? "registered" : "EMPTY";
        }
        {
          std::lock_guard<std::mutex> guard(answer_lock);
          std::snprintf(buf, sizeof(buf),
                        "dispatch 0x82F71680 %s, 0x82472828 %s, last indirect target 0x%08X", slice, inner,
                        g_last_indirect_target.load());
        }
        // work933: a null dispatcher is "not yet", not an answer:
        // latching state 2 reported "no dispatcher" for the rest of
        // the run even once the runtime published one. Un-latch so
        // the next heartbeat retries (bounded by its cadence).
        state.store(dispatcher != nullptr ? 2 : 0);
      }).detach();
      } catch (...) {
        // work898: creation failed; un-latch so a later heartbeat retries
        // instead of reporting "query in flight" for the rest of the run.
        state.store(0);
      }
    }
    return "dispatch: query started, no answer yet (a blocked answer here means the guest holds the dispatcher lock)";
  }
  if (state.load() != 2) {
    return "dispatch: the dispatcher has not answered the query, so another thread holds its mutex";
  }
  thread_local char copy[420];  // work819: copy under lock, return own buffer
  std::lock_guard<std::mutex> guard(answer_lock);
  std::snprintf(copy, sizeof(copy), "%s", buf);
  return copy;
}

// The main guest thread's host registers and host frame chain, captured once. Called from the heartbeat after the
// stall has had time to settle. Returns a static line; the caller copies it into the log.
extern "C" const char* TW2_GuestNativeBacktraceForTid(int want_tid) {
  // work819: per-caller buffer. The shared static was written by the
  // try-lock LOSER ("another backtrace in progress") while the winner
  // was formatting into it, and by the next winner while the previous
  // caller still read it -- the exact race the comment below claimed
  // to prevent.
  thread_local char out[1500];
  out[0] = 0;
  // tw2de (2026-12-11, v88): the heartbeat, the early samples and the surface-destroyed path can all ask for this at
  // the same moment. One capture at a time; the loser says so instead of racing on the shared buffer.
  // work819: out[0]=0 used to run BEFORE the try_lock and the loser snprintf'd
  // into the same out the winner was filling/returning -- the exact race the
  // lock exists to prevent. The loser now answers from its own thread_local.
  static std::mutex capture_lock;
  std::unique_lock<std::mutex> capture_guard(capture_lock, std::try_to_lock);
  if (!capture_guard.owns_lock()) {
    thread_local char busy[64];
    std::snprintf(busy, sizeof(busy), "capture: another backtrace is in progress");
    return busy;
  }
  out[0] = 0;
  if (!InstallHostCapture()) {
    std::snprintf(out, sizeof(out), "capture: sigaction failed, no host backtrace");
    return out;
  }
  // tw2de (2026-12-11, v89): 0 means "the main guest thread", which is what every earlier build asked for. A tid names
  // any thread: the v88 log has a thread burning a core in a fault loop and it is not the main one, so the main
  // thread's stack never had a chance to name it.
  char comm[32] = {0};
  int tid = want_tid;
  if (tid <= 0) {
    tid = FindGuestMainTid(comm, sizeof(comm));
    if (tid <= 0) {
      std::snprintf(out, sizeof(out), "capture: no thread named Main XThread in /proc/self/task");
      return out;
    }
  } else {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    if (FILE* f = std::fopen(path, "r")) {
      if (std::fgets(comm, sizeof(comm), f) == nullptr) {
        comm[0] = 0;
      }
      std::fclose(f);
      for (char* c = comm; *c != 0; ++c) {
        if (*c == '\n') *c = 0;
      }
    }
  }
  char state[128];
  ReadThreadState(tid, state, sizeof(state));

  const unsigned before = g_capture_seq.load(std::memory_order_acquire);
  if (::syscall(SYS_tgkill, ::getpid(), tid, HostCaptureSignal()) != 0) {
    std::snprintf(out, sizeof(out), "capture: tgkill(%d) failed, errno %d", tid, errno);
    return out;
  }
  // work819: a signal that timed out on an earlier capture can be
  // delivered late, during this one; its seq bump must not be read as
  // this thread's registers. Wait for OUR tid, not just any bump.
  for (int i = 0; i < 300 &&
              (g_capture_seq.load(std::memory_order_acquire) == before ||
               g_capture_tid.load(std::memory_order_acquire) != tid);
       ++i) {
    ::usleep(1000);
  }
  if (g_capture_seq.load(std::memory_order_acquire) == before ||
      g_capture_tid.load(std::memory_order_acquire) != tid) {
    std::snprintf(out, sizeof(out), "capture: thread %d (%s) did not take the signal (blocked or in a syscall); %s",
                  tid, comm, state);
    return out;
  }

  const unsigned seq_seen = g_capture_seq.load(std::memory_order_acquire);
  const uint64_t capture_pc = g_capture_pc.load(std::memory_order_relaxed);
  const uint64_t capture_lr = g_capture_lr.load(std::memory_order_relaxed);
  const uint64_t capture_sp = g_capture_sp.load(std::memory_order_relaxed);
  const uint64_t capture_fp = g_capture_fp.load(std::memory_order_relaxed);
  if (g_capture_seq.load(std::memory_order_acquire) != seq_seen ||
      g_capture_tid.load(std::memory_order_acquire) != tid) {
    std::snprintf(out, sizeof(out),
                  "capture: raced a late signal from another thread; retry");
    return out;
  }
  char pc_text[96];
  char lr_text[96];
  FormatHost(capture_pc, pc_text, sizeof(pc_text));
  FormatHost(capture_lr, lr_text, sizeof(lr_text));
  int used = std::snprintf(out, sizeof(out),
                           "host tid %d (%s, %s): pc %s lr %s sp 0x%llx fp 0x%llx | frames", tid, comm, state,
                           pc_text, lr_text, static_cast<unsigned long long>(capture_sp),
                           static_cast<unsigned long long>(capture_fp));

  // The frame chain is host memory on the guest thread's own stack, so a bad link would fault here rather than
  // there. The recovery point turns that into a line in this string instead of a dead app.
  Tw2Log::Recovery rec;
  if (sigsetjmp(rec.jb, 1) == 0) {
    Tw2Log::Arm(&rec);
    uint64_t fp = capture_fp;
    for (int frame = 0; frame < 12; ++frame) {
      if (fp < 0x1000u || (fp & 7u) != 0 || fp < capture_sp || fp > capture_sp + (16u << 20)) {
        break;
      }
      const auto* words = reinterpret_cast<const uint64_t*>(fp);
      const uint64_t next = words[0];
      const uint64_t ret = words[1];
      if (ret != 0) {
        char text[96];
        FormatHost(ret, text, sizeof(text));
        if (used > 0 && static_cast<size_t>(used) < sizeof(out)) {
          used += std::snprintf(out + used, sizeof(out) - static_cast<size_t>(used), " #%d %s", frame, text);
        }
      }
      if (next <= fp) {
        break;
      }
      fp = next;
    }
    Tw2Log::Disarm();
  } else {
    if (used > 0 && static_cast<size_t>(used) < sizeof(out)) {
      std::snprintf(out + used, sizeof(out) - static_cast<size_t>(used), " (frame walk faulted: %s)",
                    Tw2Log::LastFaultReport());
    }
  }
  return out;
}

// The main guest thread, which is what the heartbeat and the surface path have always asked for.
extern "C" const char* TW2_GuestNativeBacktrace() { return TW2_GuestNativeBacktraceForTid(0); }
