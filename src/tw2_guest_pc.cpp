// tw2de (2026-12-10): which guest function the main thread is inside when the log goes quiet.
//
// His v79 log (12:16) ends with the guest burning 95% of a core in the main thread for ninety seconds: no waits, no
// kernel calls after the pack0.dzip read, and not one probe entered. The probes only cover the D3D functions, so a
// spin inside game code is invisible to them, and the log cannot say where the spin is.
//
// Guest registers are memory-backed, not host registers: the generated code writes ctx.r1 and ctx.lr in the context
// struct itself (a prologue does `stwu r1,-112(r1)` and `ctx.r1.u32 = ea`, and every call writes `ctx.lr`). So
// another thread can read them. This samples the main guest thread's lr, r1 and r3 every 100 ms, counts how often
// lr repeats (a spin either holds it or cycles through a few values), and walks the guest stack window for return
// addresses inside the code range to name the call chain. Each guest address is named by the recompiled function
// that contains it, from the sorted table in tw2_guest_function_starts.cpp.
//
// What this cannot say: the function the thread is in when it is not making a call. lr then holds the return
// address of the last call that function made, so the line names that function and its callers; the callee is the
// bl target just before that return address, which is read out of the image afterwards.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include <rex/ppc/context.h>

#include "tw2_log.h"

extern "C" const uint32_t TW2_GuestFunctionStarts[];
extern "C" const uint32_t TW2_GuestFunctionStartCount;

namespace {

constexpr uint32_t kCodeLow = 0x82340000u;     // the image's code range, from the boot log
constexpr uint32_t kCodeHigh = 0x833C4CECu;
constexpr uint32_t kStackWindow = 0x4000u;     // how far up the guest stack one sample looks
constexpr uint32_t kStackLimit = 0x1F000000u;  // keeps the scan inside the 512 MB guest arena
constexpr int kDistinctMax = 8;
constexpr int kChainMax = 6;
constexpr int kNameLen = 28;

std::atomic<int> g_started{0};
std::atomic<unsigned long long> g_samples{0};
std::atomic<unsigned long long> g_same_lr{0};

std::mutex g_line_lock;
char g_line[640] = {0};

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

void SamplerLoop(void* ctx_ptr, const uint8_t* membase) {
  auto& ctx = *static_cast<PPCContext*>(ctx_ptr);
  uint32_t prev_lr = 0;
  uint32_t distinct[kDistinctMax] = {0};
  int ndistinct = 0;
  unsigned long long n = 0;
  unsigned long long same = 0;
  char chain[kChainMax][kNameLen] = {};
  int chain_n = 0;

  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);
    const uint32_t r1 = ctx.r1.u32;
    const uint32_t r3 = ctx.r3.u32;
    ++n;
    if (n > 1 && lr == prev_lr) {
      ++same;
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

    // The stack walk costs a few thousand reads, so it runs once every 500 ms rather than on every sample.
    if ((n % 5) == 1 && membase != nullptr && r1 >= 0x10000u && r1 < kStackLimit) {
      chain_n = 0;
      for (uint32_t off = 0; off < kStackWindow && chain_n < kChainMax; off += 4) {
        uint32_t word = 0;
        std::memcpy(&word, membase + r1 + off, sizeof(word));
        if (word < kCodeLow || word >= kCodeHigh) {
          continue;
        }
        char one[kNameLen];
        FormatAddr(one, sizeof(one), word);
        if (chain_n > 0 && std::strcmp(chain[chain_n - 1], one) == 0) {
          continue;
        }
        std::memcpy(chain[chain_n], one, sizeof(one));
        ++chain_n;
      }
    }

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
    char stack[200] = {0};
    for (int i = 0; i < chain_n; ++i) {
      if (i != 0) {
        Append(stack, sizeof(stack), " <- ");
      }
      Append(stack, sizeof(stack), chain[i]);
    }

    {
      std::lock_guard<std::mutex> guard(g_line_lock);
      std::snprintf(g_line, sizeof(g_line),
                    "guest lr %s r1 0x%08X r3 0x%08X | %llu samples, lr unchanged %llu | cycle %s | stack %s", lr_text,
                    r1, r3, n, same, cycle,
                    stack[0] != 0 ? stack : "(no return address in the stack window)");
    }
    g_samples.store(n);
    g_same_lr.store(same);
  }
}

}  // namespace

// ctx is the main guest thread's PPCContext (XThread::thread_state()->context()); membase is the guest arena's host
// base, so guest address G reads at membase + G.
extern "C" void TW2_GuestPcStart(void* ctx, const uint8_t* membase) {
  if (ctx == nullptr) {
    return;
  }
  if (g_started.exchange(1) != 0) {
    return;
  }
  std::thread(SamplerLoop, ctx, membase).detach();
}

extern "C" int TW2_GuestPcStarted() { return g_started.load(); }

extern "C" const char* TW2_GuestPcLine() {
  if (g_started.load() == 0) {
    return "guest lr: sampler not started (no guest thread context)";
  }
  std::lock_guard<std::mutex> guard(g_line_lock);
  return g_line[0] != 0 ? g_line : "guest lr: no sample yet";
}
