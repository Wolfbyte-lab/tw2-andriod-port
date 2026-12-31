// tw2de (2026-12-11, v97): run a guest function we never compiled, instead of pretending it returned.
//
// The v96 log shows the guest dispatching through its own vtables to addresses that are not entries in the recompiled
// function table: 0x82D7D668 from a call site at 0x82D7D440, and 0x82D78B80 from 0x82D79040. Both are in the D3D
// driver region, where the game keeps a table of sixteen-byte thunks, and both sit in the gaps between the thunks the
// codegen did emit. Until now the resolver answered every such call with a stub that returned r3 = 0, so a virtual
// method the game relies on silently did nothing.
//
// This runs the real code instead: a small interpreter for the handful of instructions a thunk uses, which hands any
// call or tail call to a compiled function straight to the compiled body. It is deliberately narrow. Anything it does
// not understand ends the same way the old stub did, r3 = 0 and a line in the log, so the worst case is the behaviour
// we already had rather than a guess about what the guest meant.

#include <atomic>
#include <bit>  // tw2de (2026-12-15): bit_cast for the FP loads and stores
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>  // work898: census spinlock yield

#include <android/log.h>

#include <rex/ppc/context.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2Indirect"

namespace {

// The guest code window this title uses. Anything outside it is data, and a call to data stays a skipped call.
constexpr uint32_t kCodeLo = 0x82000000u;
constexpr uint32_t kCodeHi = 0x84000000u;
// tw2de (2026-12-15): the budget is for a real function now, not only a thunk.
//
// The vtable slot the 20:0x run could not call, 0x82D78B80, is not a thunk: .pdata does not describe it, its
// predecessor 0x82D78B78 is an eight-byte adjustor thunk, and its body starts lwz r11,76(r3); lwz r10,168(r3);
// addi r4,r11,1; cmplwi r10,0 and then takes a critical section. A function that shape needs far more than the 64
// steps this used to allow, so the old cap would turn every give-up on the import stub into a give-up on the step
// count and change nothing. The cap stays: it is what turns a wrong walk into one line in the log instead of a hang.
constexpr int kMaxSteps = 2048;

std::atomic<unsigned long long> g_interpreted{0};
std::atomic<unsigned long long> g_gave_up{0};

// The resolver hands the target here and returns this translation unit's entry point; the generated code calls it on
// the same thread immediately afterwards.
thread_local uint32_t t_target = 0;

// work819: the lwarx reservation, per host thread (one guest thread).
// t_reservation_host is the host-order word lwarx loaded; stwcx. CASes
// against it, so a store by any other guest thread (compiled or
// interpreted) between the pair makes stwcx. fail and the guest's
// retry loop re-runs, as on the console.
thread_local uint32_t t_reservation_addr = 0;
thread_local uint32_t t_reservation_host = 0;
thread_local bool t_reservation_valid = false;

using RecompFunc = void (*)(PPCContext*, uint8_t*);
extern "C" RecompFunc TW2_LookupRecompiledFunc(uint32_t guest_addr) __attribute__((weak));

// tw2de (2026-12-15): the import stubs the walk can branch into, from src/tw2_import_stubs.cpp. Weak so a target that
// does not build that file still links; the walk then behaves exactly as it did before.
using ImportFn = void (*)(PPCContext&, uint8_t*);
extern "C" ImportFn Tw2ImportStubFor(uint32_t address) __attribute__((weak));
// work973: classification-only lookup. Tw2ImportStubFor counts and logs
// the call as answered, so census branch-dest classification through it
// answered every bc/bclr to an import twice (once classifying, once
// dispatching), and once even when nothing dispatched (blr home with
// LR at a stub, or bc/bclr dispatch escaped off). Weak with fallback to
// the answering lookup, so an older import-stub file still links.
extern "C" ImportFn Tw2ImportStubPeekFor(uint32_t address) __attribute__((weak));

inline ImportFn ImportStubAt(uint32_t address) {
  return Tw2ImportStubFor != nullptr ? Tw2ImportStubFor(address) : nullptr;
}
inline ImportFn ImportStubPeekAt(uint32_t address) {
  return Tw2ImportStubPeekFor != nullptr ? Tw2ImportStubPeekFor(address) : ImportStubAt(address);
}

// work722 (interp722): spec fixes for this interpreter (rotate mask, rlwnm
// operands, indexed RA=0, shift counts >= 32, bc/bclr link bit, bcctr
// condition, dcbz alignment, record CR0, subfic carry, cmp L bit, lwa).
// Escape tw2-no-interp722.txt restores the head semantics exactly; restart
// to toggle. Registration (selftest inventory + MainActivity Reset row) is
// the integrator's, announced before any push.
extern "C" bool TW2_FlagFilePresent(const char* name) __attribute__((weak));
bool Interp722Off() {
  static const bool off = TW2_FlagFilePresent != nullptr && TW2_FlagFilePresent("tw2-no-interp722.txt");
  return off;
}
std::atomic<unsigned long long> g_interp722_fixes{0};

// work723 (census723): LOG-ONLY uncompiled-function census. Applies after
// interp722; changes no guest-visible behaviour (counters + capped lines +
// heartbeat fields only). Escape tw2-no-census723.txt silences counting and
// census lines, behaviour identical either way; restart to toggle.
// Registration (selftest inventory + MainActivity Reset row, merged with the
// interp722/sem723 escapes) is the integrator's, announced before any push.
// Divergence classes count executions where head semantics and corrected
// semantics give different results (shadow compare), not mere executions;
// exec classes count executions only and are labelled as such in the line.
// work723 (sem723): VMX merge/pack + addic RA=0 spec fixes (see sites).
// Escape tw2-no-sem723.txt restores head semantics exactly; restart to
// toggle. Registration merged with interp722/census723 escapes.
bool Sem723Off() {
  static const bool off = TW2_FlagFilePresent != nullptr && TW2_FlagFilePresent("tw2-no-sem723.txt");
  return off;
}
bool Census723Off() {
  static const bool off = TW2_FlagFilePresent != nullptr && TW2_FlagFilePresent("tw2-no-census723.txt");
  return off;
}
enum CensusClass723 {
  kC723Rlwinm, kC723Rlwimi, kC723Rlwnm, kC723Ra0, kC723Shift32, kC723Link,
  kC723BcctrNotTaken, kC723Dcbz, kC723LwaExec, kC723RcCr0, kC723SubficCa,
  kC723CmpLExec, kC723VmxDiv, kC723AddicRa0, kC723OeExec, kC723UpdateRa0Exec,
  kC723ClassCount
};
std::atomic<unsigned long long> g_c723_class[kC723ClassCount];
std::atomic<unsigned long long> g_c723_entry_import{0}, g_c723_entry_outside{0};
std::atomic<unsigned long long> g_c723_bc_import{0}, g_c723_bc_compiled{0}, g_c723_bc_other{0};
std::atomic<unsigned long long> g_c723_bclr_import{0}, g_c723_bclr_compiled{0}, g_c723_bclr_other{0};
std::atomic<unsigned long long> g_c723_lwarx{0}, g_c723_stwcx{0}, g_c723_stwcx_no_res{0};
std::atomic<unsigned long long> g_c723_vmx_exec{0}, g_c723_entry_high32{0};
std::atomic<unsigned long long> g_c723_steps_total{0}, g_c723_steps_max{0};
std::atomic<unsigned long long> g_c723_step_bucket[6];
std::atomic<unsigned long long> g_c723_hist[64];
std::atomic<unsigned long long> g_c723_target_overflow{0}, g_c723_giveup_overflow{0};
thread_local bool t_c723_walk_diverged = false;
thread_local uint32_t t_c723_res_ea = 0;
thread_local bool t_c723_res_valid = false;
void Census723Note(int cls) {
  if (Census723Off()) return;
  g_c723_class[cls].fetch_add(1, std::memory_order_relaxed);
  t_c723_walk_diverged = true;
}
void Census723NoteIf(int cls, bool cond) { if (cond) Census723Note(cls); }
// Distinct-target and distinct-give-up tables (entry/exit/give-up only, never
// per step; one spinlock, held for a 64-slot scan at most).
struct Census723Target { uint32_t target = 0; unsigned long long walks = 0, giveups = 0, diverged_walks = 0; };
struct Census723GiveUp { uint32_t target = 0, pc = 0, inst = 0; int reason = -1; unsigned long long n = 0; };
Census723Target g_c723_targets[64];
Census723GiveUp g_c723_giveups[32];
std::atomic<bool> g_c723_lock{false};
struct Census723Lock {
  // work898: yield under contention. This spinlock is taken on every
  // interpreted walk's entry (and give-up/heartbeat line); a pure exchange
  // spin burns the core and hammers the lock word while the holder -- a
  // guest thread that may be pinned to a little core or preempted -- tries
  // to finish its 64-slot scan, delaying exactly the threads it waits for.
  Census723Lock() {
    for (int spins = 0; g_c723_lock.exchange(true, std::memory_order_acquire); ++spins) {
      if (spins >= 64)
        std::this_thread::yield();
    }
  }
  ~Census723Lock() { g_c723_lock.store(false, std::memory_order_release); }
};
void Census723TargetSeen(uint32_t target) {
  if (Census723Off()) return;
  bool first = false; unsigned long long distinct = 0;
  {
    Census723Lock lock;
    for (auto& e : g_c723_targets) {
      if (e.target == target) { ++e.walks; return; }
      if (e.target != 0) ++distinct;
    }
    for (auto& e : g_c723_targets) if (e.target == 0) { e.target = target; e.walks = 1; first = true; break; }
    if (!first) g_c723_target_overflow.fetch_add(1, std::memory_order_relaxed);
  }
  if (first && distinct < 24) {
    TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, "[census723] distinct target #%llu 0x%08X first walk", distinct + 1, target);
  }
}
void Census723WalkDone(uint32_t target, int steps, const uint32_t hist[64], bool diverged) {
  if (Census723Off()) return;
  g_c723_steps_total.fetch_add(uint64_t(steps), std::memory_order_relaxed);
  unsigned long long cur = g_c723_steps_max.load(std::memory_order_relaxed);
  while (uint64_t(steps) > cur &&
         !g_c723_steps_max.compare_exchange_weak(cur, uint64_t(steps), std::memory_order_relaxed)) {}
  const int b = steps <= 4 ? 0 : steps <= 16 ? 1 : steps <= 64 ? 2 : steps <= 256 ? 3 : steps <= 1024 ? 4 : 5;
  g_c723_step_bucket[b].fetch_add(1, std::memory_order_relaxed);
  for (int i = 0; i < 64; ++i) if (hist[i]) g_c723_hist[i].fetch_add(hist[i], std::memory_order_relaxed);
  if (diverged) {
    Census723Lock lock;
    for (auto& e : g_c723_targets) if (e.target == target) { ++e.diverged_walks; break; }
  }
}
void Census723GiveUp(uint32_t target, uint32_t pc, uint32_t inst, int reason) {
  if (Census723Off()) return;
  bool first = false; unsigned long long distinct = 0;
  {
    Census723Lock lock;
    for (auto& e : g_c723_targets) if (e.target == target) { ++e.giveups; break; }
    for (auto& e : g_c723_giveups) {
      if (e.reason >= 0 && e.target == target && e.pc == pc && e.inst == inst && e.reason == reason) { ++e.n; return; }
      if (e.reason >= 0) ++distinct;
    }
    for (auto& e : g_c723_giveups) if (e.reason < 0) {
      e.target = target; e.pc = pc; e.inst = inst; e.reason = reason; e.n = 1; first = true; break;
    }
    if (!first) g_c723_giveup_overflow.fetch_add(1, std::memory_order_relaxed);
  }
  if (first && distinct < 16) {
    TW2_LOG(ANDROID_LOG_INFO, LOG_TAG,
            "[census723] distinct give-up #%llu target 0x%08X pc 0x%08X word 0x%08X op %u reason %d",
            distinct + 1, target, pc, inst, (inst >> 26) & 0x3Fu, reason);
  }
}
void Census723BranchDest(uint32_t dest, bool is_bc) {
  if (Census723Off()) return;
  const int kind = ImportStubPeekAt(dest) != nullptr ? 0  // work973: classify, do not answer
                   : (TW2_LookupRecompiledFunc != nullptr && TW2_LookupRecompiledFunc(dest) != nullptr) ? 1 : 2;
  std::atomic<unsigned long long>* tab[3] = {
      is_bc ? &g_c723_bc_import : &g_c723_bclr_import,
      is_bc ? &g_c723_bc_compiled : &g_c723_bclr_compiled,
      is_bc ? &g_c723_bc_other : &g_c723_bclr_other};
  tab[kind]->fetch_add(1, std::memory_order_relaxed);
}
// VMX merge/pack shadow: head result vs compiled-codegen result (vector.cpp
// emit_vec_int_binary_swapped = op(vB,vA); vpkshus packus(vB,vA)). Counts
// divergence whichever semantics the walk itself executes, so the number
// still prices head after sem723 lands. kind: 0 vmrghb, 1 vmrglb, 2 vpkshus.
void Census723Vmx(const PPCVRegister& a, const PPCVRegister& b, int kind) {
  if (Census723Off()) return;
  g_c723_vmx_exec.fetch_add(1, std::memory_order_relaxed);
  uint8_t head[16], comp[16];
  auto sat = [](int v) { return uint8_t(v < 0 ? 0 : (v > 255 ? 255 : v)); };
  for (int i = 0; i < 8; ++i) {
    if (kind == 0) { head[i*2] = a.u8[i]; head[i*2+1] = b.u8[i];
                     comp[i*2] = b.u8[8+i]; comp[i*2+1] = a.u8[8+i]; }
    else if (kind == 1) { head[i*2] = a.u8[8+i]; head[i*2+1] = b.u8[8+i];
                          comp[i*2] = b.u8[i]; comp[i*2+1] = a.u8[i]; }
    else { head[i] = sat(a.s16[i]); head[i+8] = sat(b.s16[i]);
           comp[i] = sat(b.s16[i]); comp[i+8] = sat(a.s16[i]); }
  }
  Census723NoteIf(kC723VmxDiv, std::memcmp(head, comp, 16) != 0);
}
struct Census723WalkGuard {
  uint32_t target; const int* step; const uint32_t* hist; bool saved_diverged;
  uint32_t saved_res_ea; bool saved_res_valid;
  Census723WalkGuard(uint32_t t, const int* st, const uint32_t* h)
      : target(t), step(st), hist(h), saved_diverged(t_c723_walk_diverged),
        saved_res_ea(t_c723_res_ea), saved_res_valid(t_c723_res_valid) {
    t_c723_walk_diverged = false;
    // work903: scope the census reservation shadow like the real
    // reservation (work874). Unscoped, a walk ending after lwarx left it
    // valid, so the next walk's stwcx. to the same EA was not counted as
    // no-reservation; a nested walk likewise overwrote the outer shadow.
    t_c723_res_valid = false;
    Census723TargetSeen(target);
  }
  ~Census723WalkGuard() {
    Census723WalkDone(target, *step, hist, t_c723_walk_diverged);
    t_c723_walk_diverged = saved_diverged;
    t_c723_res_ea = saved_res_ea;
    t_c723_res_valid = saved_res_valid;
  }
};
void NoteInterp722(const char* what, uint32_t pc, uint32_t inst) {
  // census723: bucket the correction by class (divergence where the site
  // already shadow-compared; lwa is execution-only, labelled exec).
  if (!Census723Off()) {
    const int cls = std::strcmp(what, "rlwinm mask") == 0 ? kC723Rlwinm
                    : std::strcmp(what, "rlwnm") == 0 ? kC723Rlwnm
                    : std::strcmp(what, "bcl link") == 0 || std::strcmp(what, "blrl link") == 0 ? kC723Link
                    : std::strcmp(what, "bcctr not taken") == 0 ? kC723BcctrNotTaken
                    : std::strcmp(what, "sraw>=32") == 0 ? kC723Shift32
                    : std::strcmp(what, "dcbz align") == 0 ? kC723Dcbz
                    : std::strcmp(what, "lwa") == 0 ? kC723LwaExec : -1;
    if (cls >= 0) Census723Note(cls);
  }
  const unsigned long long n = g_interp722_fixes.fetch_add(1, std::memory_order_relaxed);
  if (n < 8) {
    TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, "[interp722] %s corrected at 0x%08X (word 0x%08X), fix %llu", what, pc, inst, n);
  }
}

// work723 (interp723, canonical order: after interp722 + census723 +
// sem723): remaining-opcode audit fixes. isync (primary 19, XO 150) was
// misdecoded as stwcx. because the 19/31 block never gated the arithmetic
// cases on op == 31; bctrl to an uncompiled target never set LR, so the
// callee returned to the stale LR and truncated the caller; bc/bclr taken
// to an import/compiled target were interpreted instead of dispatched
// (import-stub bytes give up); vcmpnezh. lacked the zero term its name and
// vcmpnezb. both have; invalid DS forms (58/3, 62/2, 62/3) decoded as
// ld/ldu/std/stdu; the callee-saved guard restored only the low half of
// r1. sync/eieio/cache ops are nops in this coherent-memory model instead
// of give-ups. The addic/addic. RA=0 fix (lane E4) duplicates sem723 and
// is deduped into that single site below: head semantics there need BOTH
// tw2-no-sem723.txt and tw2-no-interp723.txt; either escape alone leaves
// the other lane's fix live. Escape tw2-no-interp723.txt otherwise
// restores the interp722+census723+sem723 semantics exactly; restart to
// toggle. Registration (selftest inventory + MainActivity Reset row) is
// merged in the canonical registration step, announced before any push.
bool Interp723Off() {
  static const bool off = TW2_FlagFilePresent != nullptr && TW2_FlagFilePresent("tw2-no-interp723.txt");
  return off;
}
std::atomic<unsigned long long> g_interp723_fixes{0};
void NoteInterp723(const char* what, uint32_t pc, uint32_t inst) {
  const unsigned long long n = g_interp723_fixes.fetch_add(1, std::memory_order_relaxed);
  if (n < 8) {
    TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, "[interp723] %s corrected at 0x%08X (word 0x%08X), fix %llu", what, pc, inst, n);
  }
}

// work825: aligned guest accesses are single-copy atomic, as on the
// console. The byte-wise forms raced every other guest thread (compiled
// or interpreted) touching the same word: a reader could observe half of
// one store and half of the next, and the 64-bit forms below tore
// between their two word halves even where the compiler idiom-recognised
// each half into one access. Relaxed ordering: plain lwz/stw carry no
// acquire/release on PPC either; ordering stays the guest's sync/isync
// responsibility. Unaligned accesses keep the byte-wise form (the
// console handles them, slowly; no atomic form exists for them here).
inline uint32_t Load32(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  if ((reinterpret_cast<uintptr_t>(p) & 3u) == 0u) {
    return __builtin_bswap32(__atomic_load_n(
        reinterpret_cast<const uint32_t*>(p), __ATOMIC_RELAXED));
  }
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t Load16(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  if ((reinterpret_cast<uintptr_t>(p) & 1u) == 0u) {
    return __builtin_bswap16(__atomic_load_n(
        reinterpret_cast<const uint16_t*>(p), __ATOMIC_RELAXED));
  }
  return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

inline void Store32(uint8_t* base, uint32_t addr, uint32_t v) {
  uint8_t* p = base + addr;
  if ((reinterpret_cast<uintptr_t>(p) & 3u) == 0u) {
    __atomic_store_n(reinterpret_cast<uint32_t*>(p), __builtin_bswap32(v),
                     __ATOMIC_RELAXED);
    return;
  }
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

inline void Store16(uint8_t* base, uint32_t addr, uint16_t v) {
  uint8_t* p = base + addr;
  if ((reinterpret_cast<uintptr_t>(p) & 1u) == 0u) {
    __atomic_store_n(reinterpret_cast<uint16_t*>(p), __builtin_bswap16(v),
                     __ATOMIC_RELAXED);
    return;
  }
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}

inline uint64_t Load64(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  if ((reinterpret_cast<uintptr_t>(p) & 7u) == 0u) {
    return __builtin_bswap64(__atomic_load_n(
        reinterpret_cast<const uint64_t*>(p), __ATOMIC_RELAXED));
  }
  return (uint64_t(Load32(base, addr)) << 32) | uint64_t(Load32(base, addr + 4));
}

inline void Store64(uint8_t* base, uint32_t addr, uint64_t v) {
  uint8_t* p = base + addr;
  if ((reinterpret_cast<uintptr_t>(p) & 7u) == 0u) {
    __atomic_store_n(reinterpret_cast<uint64_t*>(p), __builtin_bswap64(v),
                     __ATOMIC_RELAXED);
    return;
  }
  Store32(base, addr, uint32_t(v >> 32));
  Store32(base, addr + 4, uint32_t(v));
}

inline uint8_t Load8(const uint8_t* base, uint32_t addr) {
  return __atomic_load_n(base + addr, __ATOMIC_RELAXED);
}

inline void Store8(uint8_t* base, uint32_t addr, uint8_t v) {
  __atomic_store_n(base + addr, v, __ATOMIC_RELAXED);
}

PPCRegister& Reg(PPCContext& c, int i) {
  switch (i) {
    case 0: return c.r0;
    case 1: return c.r1;
    case 2: return c.r2;
    case 3: return c.r3;
    case 4: return c.r4;
    case 5: return c.r5;
    case 6: return c.r6;
    case 7: return c.r7;
    case 8: return c.r8;
    case 9: return c.r9;
    case 10: return c.r10;
    case 11: return c.r11;
    case 12: return c.r12;
    case 13: return c.r13;
    case 14: return c.r14;
    case 15: return c.r15;
    case 16: return c.r16;
    case 17: return c.r17;
    case 18: return c.r18;
    case 19: return c.r19;
    case 20: return c.r20;
    case 21: return c.r21;
    case 22: return c.r22;
    case 23: return c.r23;
    case 24: return c.r24;
    case 25: return c.r25;
    case 26: return c.r26;
    case 27: return c.r27;
    case 28: return c.r28;
    case 29: return c.r29;
    case 30: return c.r30;
    default: return c.r31;
  }
}

inline uint32_t Gpr(PPCContext& c, int i) { return Reg(c, i).u32; }
inline void SetGpr(PPCContext& c, int i, uint32_t v) { Reg(c, i).u64 = v; }

// tw2de (2026-12-15): the floating-point registers, for the FP loads and stores below. The interpreter had none of
// them, and that is exactly where it gave up on the first skipped call: 0x829F5224 holds 0xC02B0040, which is
// lfs f1,64(r11), primary opcode 48.
PPCRegister& Fpr(PPCContext& c, int i) {
  switch (i) {
    case 0: return c.f0;
    case 1: return c.f1;
    case 2: return c.f2;
    case 3: return c.f3;
    case 4: return c.f4;
    case 5: return c.f5;
    case 6: return c.f6;
    case 7: return c.f7;
    case 8: return c.f8;
    case 9: return c.f9;
    case 10: return c.f10;
    case 11: return c.f11;
    case 12: return c.f12;
    case 13: return c.f13;
    case 14: return c.f14;
    case 15: return c.f15;
    case 16: return c.f16;
    case 17: return c.f17;
    case 18: return c.f18;
    case 19: return c.f19;
    case 20: return c.f20;
    case 21: return c.f21;
    case 22: return c.f22;
    case 23: return c.f23;
    case 24: return c.f24;
    case 25: return c.f25;
    case 26: return c.f26;
    case 27: return c.f27;
    case 28: return c.f28;
    case 29: return c.f29;
    case 30: return c.f30;
    default: return c.f31;
  }
}

PPCCRRegister& CrField(PPCContext& c, int f) {
  switch (f & 7) {
    case 0: return c.cr0;
    case 1: return c.cr1;
    case 2: return c.cr2;
    case 3: return c.cr3;
    case 4: return c.cr4;
    case 5: return c.cr5;
    case 6: return c.cr6;
    default: return c.cr7;
  }
}

// tw2de (2026-12-19): the vector file, for the handful of VMX instructions a switch case in the guest needs. The
// context keeps v0..v127 as separate 16-byte unions, so the low 32 are named one by one the way the GPRs are.
PPCVRegister& VecReg(PPCContext& c, int i) {
  switch (i & 31) {
    case 0: return c.v0;
    case 1: return c.v1;
    case 2: return c.v2;
    case 3: return c.v3;
    case 4: return c.v4;
    case 5: return c.v5;
    case 6: return c.v6;
    case 7: return c.v7;
    case 8: return c.v8;
    case 9: return c.v9;
    case 10: return c.v10;
    case 11: return c.v11;
    case 12: return c.v12;
    case 13: return c.v13;
    case 14: return c.v14;
    case 15: return c.v15;
    case 16: return c.v16;
    case 17: return c.v17;
    case 18: return c.v18;
    case 19: return c.v19;
    case 20: return c.v20;
    case 21: return c.v21;
    case 22: return c.v22;
    case 23: return c.v23;
    case 24: return c.v24;
    case 25: return c.v25;
    case 26: return c.v26;
    case 27: return c.v27;
    case 28: return c.v28;
    case 29: return c.v29;
    case 30: return c.v30;
    case 31: return c.v31;
    default: return c.v0;
  }
}

void SetCompare(PPCContext& c, int field, uint32_t a, uint32_t b, bool is_signed) {
  PPCCRRegister& cr = CrField(c, field);
  const bool lt = is_signed ? (int32_t(a) < int32_t(b)) : (a < b);
  const bool gt = is_signed ? (int32_t(a) > int32_t(b)) : (a > b);
  cr.lt = lt ? 1 : 0;
  cr.gt = gt ? 1 : 0;
  cr.eq = (!lt && !gt) ? 1 : 0;
  cr.so = c.xer.so;
}

inline uint32_t CrBit(PPCContext& c, int bit) {
  const PPCCRRegister& cr = CrField(c, bit >> 2);
  switch (bit & 3) {
    case 0: return cr.lt;
    case 1: return cr.gt;
    case 2: return cr.eq;
    default: return cr.so;
  }
}

// tw2de (2026-12-11, v99): the BO field, decoded properly.
//
// The old test knew only two shapes: "0x14 bits set, branch always" and "otherwise branch if the CR bit is set".
// That is right for blr (BO 20) and for beq (BO 12), and wrong for every countdown branch: bdnz (BO 16) and bdz
// (BO 18) decrement CTR and test it, and the old test read them as a CR-bit test and never touched CTR. A thunk that
// sets up a loop with mtctr and closes it with bdnz would then never terminate on its own.
//
// BO bit 0x10: do not test the CR bit. 0x08: branch if the bit is set (else if clear). 0x04: do not decrement CTR.
// 0x02: with the decrement, branch if CTR is zero (else if non-zero).
bool BranchTaken(PPCContext& ctx, int bo, int bi) {
  bool ctr_ok = true;
  if ((bo & 0x04) == 0) {
    ctx.ctr.u32 = ctx.ctr.u32 - 1;
    ctr_ok = (bo & 0x02) != 0 ? (ctx.ctr.u32 == 0) : (ctx.ctr.u32 != 0);
  }
  bool cond_ok = true;
  if ((bo & 0x10) == 0) {
    const bool bit = CrBit(ctx, bi) != 0;
    cond_ok = (bo & 0x08) != 0 ? bit : !bit;
  }
  return ctr_ok && cond_ok;
}

uint32_t RotlMaskOld722(uint32_t v, int sh, int mb, int me) {
  const int shl = sh & 31;
  const uint32_t rot = shl == 0 ? v : ((v << shl) | (v >> (32 - shl)));
  uint32_t mask = 0;
  for (int i = 0; i < 32; ++i) {
    const int b = (i + shl) & 31;
    const bool in_range = (mb <= me) ? (i >= mb && i <= me) : (i >= mb || i <= me);
    if (in_range) mask |= (1u << b);
  }
  return rot & mask;
}

// work722 D1: MB/ME are PPC bit numbers (0 = MSB). The old mask put bit i of
// the range at host bit i+sh, which is right only for the slwi/srwi idioms
// and wrong for 30752 of 32768 (sh,mb,me) triples: clrlwi r,24 kept the top
// byte instead of the low byte. The mask does not rotate with the value.
uint32_t RotlMask(uint32_t v, int sh, int mb, int me) {
  if (Interp722Off()) return RotlMaskOld722(v, sh, mb, me);
  const int shl = sh & 31;
  const uint32_t rot = shl == 0 ? v : ((v << shl) | (v >> (32 - shl)));
  uint32_t mask = 0;
  for (int i = mb;; i = (i + 1) & 31) {
    mask |= (1u << (31 - i));
    if (i == me) break;
  }
  return rot & mask;
}

// work722: record-form CR0 (Rc bit) for the arithmetic/logical group.
void RecordCr0(PPCContext& c, uint32_t inst, uint32_t result) {
  if (!Interp722Off() && (inst & 1u) != 0) {
    const PPCCRRegister before = c.cr0;
    SetCompare(c, 0, result, 0, true);
    Census723NoteIf(kC723RcCr0, before.lt != c.cr0.lt || before.gt != c.cr0.gt || before.eq != c.cr0.eq ||
                                before.so != c.cr0.so);  // work903: SO-only change is divergence too
  }
}

// Runs the compiled body of a function we do have. Returns true when the guest state is fully updated, which is the
// case for a tail call: the callee returns to our caller exactly as the guest intended.
void CallCompiled(PPCContext& ctx, uint8_t* base, uint32_t target) {
  RecompFunc fn = TW2_LookupRecompiledFunc != nullptr ? TW2_LookupRecompiledFunc(target) : nullptr;
  if (fn == nullptr) {
    return;
  }
  fn(&ctx, base);
}

// tw2de (2026-12-11, v101): the last give-up, kept so the heartbeat can print it.
//
// v98, v99 and v100 each ended with "given up: 2" and no line saying why: ReportGiveUp writes its line once per
// call through TW2_LOG, and in every one of those logs the line either landed inside a binary run or was dropped by
// the digest, so the one fact we needed was the one we could not read. The details are kept here and printed on the
// heartbeat instead, which is a line that always survives.
std::atomic<uint32_t> g_giveup_pc{0};
std::atomic<uint32_t> g_giveup_inst{0};
std::atomic<int> g_giveup_reason{0};  // 0 none, 1 not an instruction this runs, 2 step limit, 3 pc outside the code

// tw2de (2026-12-13, v105): the words at the target and at the stopping point, so one run says whether the
// interpreter was reading the code it thinks it was. A give-up at a save-helper address with a word that is not a
// save-helper instruction means the walk went somewhere unexpected, which is a different bug from a missing opcode.
// tw2de (2026-12-15): name the primary opcode in the give-up line, so the next gap is readable from the log alone
// instead of costing a round trip through the tree. Only the names matter here; the interpreter's own switch is the
// authority on what it runs.
const char* PrimaryOpName(uint32_t op) {
  switch (op) {
    case 4: return "VMX";
    case 5: return "VMX128";
    case 6: return "VMX128";
    case 7: return "mulli";
    case 8: return "subfic";
    case 10: return "cmpli";
    case 11: return "cmpi";
    case 12: return "addic";
    case 13: return "addic.";
    case 14: return "addi";
    case 15: return "addis";
    case 16: return "bc";
    case 17: return "sc";
    case 18: return "b";
    case 19: return "bclr/bcctr";
    case 20: return "rlwimi";
    case 21: return "rlwinm";
    case 23: return "rlwnm";
    case 24: return "ori";
    case 25: return "oris";
    case 26: return "xori";
    case 27: return "xoris";
    case 28: return "andi.";
    case 29: return "andis.";
    case 30: return "rld (64-bit rotate)";
    case 31: return "extended (arith/logic/mtspr)";
    case 32: return "lwz";
    case 33: return "lwzu";
    case 34: return "lbz";
    case 35: return "lbzu";
    case 36: return "stw";
    case 37: return "stwu";
    case 38: return "stb";
    case 39: return "stbu";
    case 40: return "lhz";
    case 41: return "lhzu";
    case 42: return "lha";
    case 43: return "lhau";
    case 44: return "sth";
    case 45: return "sthu";
    case 46: return "lmw";
    case 47: return "stmw";
    case 48: return "lfs";
    case 49: return "lfsu";
    case 50: return "lfd";
    case 51: return "lfdu";
    case 52: return "stfs";
    case 53: return "stfsu";
    case 54: return "stfd";
    case 55: return "stfdu";
    case 56: return "psq_l";
    case 57: return "psq_lu";
    case 58: return "ld/ldu/lwa";
    case 59: return "extended FP single";
    case 60: return "psq_st";
    case 61: return "psq_stu";
    case 62: return "std/stdu";
    case 63: return "extended FP";
    default: return "unclassified";
  }
}

// tw2de (2026-12-19): name the first few *distinct* stopping points, not the first few occurrences. One missing
// opcode gives up thousands of times at the same word, which used to spend the whole allowance on one address and
// leave any second gap in the same run unnamed. A duplicate line under a race is harmless.
struct GiveUpSeen {
  std::atomic<uint64_t> words[6];
  std::atomic<int> count{0};
  GiveUpSeen() {
    for (auto& w : words) w.store(~0ull);
  }
};

bool ShouldReportGiveUp(uint32_t pc, uint32_t inst, int reason) {
  static GiveUpSeen seen;
  // work825: claim a slot by CAS. The check-then-claim form let two
  // threads giving up on the same new word both pass the duplicate scan
  // and spend two of the six distinct slots on one word, hiding a later
  // distinct gap the distinct reporting was added to name.
  // work903: key on (reason, word), with pc standing in for word 0. The
  // pc-outside and step-limit give-ups both report inst=0, so keying on
  // the word alone let the first such give-up suppress every later one
  // at a different pc; word 0xFFFFFFFF also collided with the empty
  // sentinel and never reported at all.
  const uint64_t key = (uint64_t(uint32_t(reason)) << 32) | (inst != 0 ? inst : pc);
  for (auto& w : seen.words) {
    uint64_t cur = w.load(std::memory_order_relaxed);
    if (cur == key) return false;
    if (cur == ~0ull &&
        w.compare_exchange_strong(cur, key, std::memory_order_relaxed)) {
      seen.count.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    if (cur == key) return false;  // another thread claimed it for us
  }
  return false;
}

void ReportGiveUp(uint32_t pc, uint32_t inst, int reason, const uint8_t* base, uint32_t target) {
  Census723GiveUp(target, pc, inst, reason);
  g_giveup_pc.store(pc, std::memory_order_relaxed);
  g_giveup_inst.store(inst, std::memory_order_relaxed);
  g_giveup_reason.store(reason, std::memory_order_relaxed);
  const unsigned long long give_up_n = g_gave_up.fetch_add(1, std::memory_order_relaxed) + 1;
  if (ShouldReportGiveUp(pc, inst, reason)) {
    // tw2de (2026-12-13, v105): both byte orders and the primary opcode, because the phone log's
    // "instruction 0xFBA1FFE0 at 0x8286BE7C" is not the instruction the image has at that address under either
    // reading, and the helper it sits in is a save-register stub whose body is known. Printing the raw word,
    // the swapped word and the opcode of each settles which one the interpreter actually read, from the log
    // alone, with no second run to dump memory.
    const uint32_t swapped = __builtin_bswap32(inst);
    char around[128];
    around[0] = 0;
    // work874: only dump words inside the code window; pc here is often
    // the rejected out-of-window branch target, and base+pc may be
    // unmapped -- reporting a give-up must not fault.
    if (base != nullptr && pc >= kCodeLo && pc <= kCodeHi - 16u) {
      std::snprintf(around, sizeof(around), " | at pc %08X %08X %08X %08X", Load32(base, pc), Load32(base, pc + 4),
                    Load32(base, pc + 8), Load32(base, pc + 12));
    }
    char at_target[128];
    at_target[0] = 0;
    if (base != nullptr && target >= kCodeLo && target <= kCodeHi - 16u) {
      std::snprintf(at_target, sizeof(at_target), " | at target %08X %08X %08X %08X", Load32(base, target),
                    Load32(base, target + 4), Load32(base, target + 8), Load32(base, target + 12));
    }
    TW2_LOG(ANDROID_LOG_INFO, LOG_TAG,
            "uncompiled call: give-up %llu, target 0x%08X, stopped at 0x%08X (word 0x%08X op %u %s, swapped 0x%08X op %u, "
            "reason %d)%s%s; the call is skipped the way it always was",
            give_up_n, target, pc, inst, (inst >> 26) & 0x3Fu, PrimaryOpName((inst >> 26) & 0x3Fu), swapped,
            (swapped >> 26) & 0x3Fu, reason, around, at_target);
  }
}

}  // namespace

namespace {

// tw2de (2026-12-18): restores the registers the PowerPC ABI makes a callee's responsibility, on every way out of
// the interpreted walk. The give-up paths used to do this by hand; a normal return, a tail branch into compiled code
// and the import-stub returns did not, and those are the paths a function that never reaches its own epilogue takes
// most often. One guard covers all of them, and reports when it actually changed something, which is the evidence
// that the interpreter was the thing losing a register.
std::atomic<unsigned long long> g_callee_saved_calls{0};
std::atomic<unsigned long long> g_callee_saved_repairs{0};

struct Tw2CalleeSavedGuard {
  PPCContext& ctx;
  uint64_t entry_r1;  // work723: full width, the walk zero-extends r1 via SetGpr
  uint64_t nv[19];
  // work973: v20-v31 are callee-saved in every PPC ABI (the Xbox 360 set
  // is a superset), but the guard restored only GPRs + r1. A walk whose
  // VMX case writes vd in 20..31 and then gives up / hits the step limit
  // left the callee's working vector where the caller's saved one
  // belongs -- the exact corruption this guard exists to repair. A
  // conforming callee saves via stvx first (give-up, no clobber), so
  // this bites only scratch use of the high VRs; restoring entry values
  // is a no-op on every ABI-conforming path, as with r13-r31.
  PPCVRegister nv_v[12];
  bool done;

  explicit Tw2CalleeSavedGuard(PPCContext& c) : ctx(c), entry_r1(c.r1.u64), done(false) {
    nv[0] = c.r13.u64; nv[1] = c.r14.u64; nv[2] = c.r15.u64; nv[3] = c.r16.u64; nv[4] = c.r17.u64;
    nv[5] = c.r18.u64; nv[6] = c.r19.u64; nv[7] = c.r20.u64; nv[8] = c.r21.u64; nv[9] = c.r22.u64;
    nv[10] = c.r23.u64; nv[11] = c.r24.u64; nv[12] = c.r25.u64; nv[13] = c.r26.u64; nv[14] = c.r27.u64;
    nv[15] = c.r28.u64; nv[16] = c.r29.u64; nv[17] = c.r30.u64; nv[18] = c.r31.u64;
    for (int i = 0; i < 12; ++i) nv_v[i] = VecReg(c, 20 + i);
    g_callee_saved_calls.fetch_add(1, std::memory_order_relaxed);
  }

  ~Tw2CalleeSavedGuard() { Restore(); }

  void Restore() {
    if (done) return;
    done = true;
    uint64_t* live[19] = {&ctx.r13.u64, &ctx.r14.u64, &ctx.r15.u64, &ctx.r16.u64, &ctx.r17.u64,
                          &ctx.r18.u64, &ctx.r19.u64, &ctx.r20.u64, &ctx.r21.u64, &ctx.r22.u64,
                          &ctx.r23.u64, &ctx.r24.u64, &ctx.r25.u64, &ctx.r26.u64, &ctx.r27.u64,
                          &ctx.r28.u64, &ctx.r29.u64, &ctx.r30.u64, &ctx.r31.u64};
    uint32_t changed = 0;
    const uint32_t r1_now = uint32_t(ctx.r1.u32);
    const uint32_t r31_now = uint32_t(ctx.r31.u64);
    for (int i = 0; i < 19; ++i) {
      if (*live[i] != nv[i]) changed |= (1u << i);
      *live[i] = nv[i];
    }
    for (int i = 0; i < 12; ++i) {  // work973: mask bit 20 = any v20-v31 repaired
      PPCVRegister& live_v = VecReg(ctx, 20 + i);
      if (std::memcmp(&live_v, &nv_v[i], sizeof(PPCVRegister)) != 0) changed |= (1u << 20);
      live_v = nv_v[i];
    }
    if (r1_now != uint32_t(entry_r1)) changed |= (1u << 19);
    if (Interp723Off()) {
      ctx.r1.u32 = uint32_t(entry_r1);
    } else {
      if (ctx.r1.u64 != entry_r1 && (entry_r1 >> 32) != 0) NoteInterp723("guard r1 upper", 0, 0);
      ctx.r1.u64 = entry_r1;
    }
    if (changed == 0) return;
    const unsigned long long n = g_callee_saved_repairs.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) {
      TW2_LOG(ANDROID_LOG_INFO, LOG_TAG,
              "interp guard: repair %llu of %llu walks, mask 0x%05X, r1 0x%08X -> 0x%08X, r31 0x%08X -> 0x%08X",
              n, g_callee_saved_calls.load(std::memory_order_relaxed), changed, r1_now, uint32_t(entry_r1), r31_now,
              uint32_t(nv[18]));
    }
  }
};

// work874: scope the lwarx reservation to one walk (see above).
struct Tw2ReservationGuard {
  uint32_t addr;
  uint32_t host;
  bool valid;
  Tw2ReservationGuard()
      : addr(t_reservation_addr), host(t_reservation_host), valid(t_reservation_valid) {
    t_reservation_valid = false;
  }
  ~Tw2ReservationGuard() {
    t_reservation_addr = addr;
    t_reservation_host = host;
    t_reservation_valid = valid;
  }
};

}  // namespace

// tw2de (2026-12-18): read by the probe report line, so one log line says whether the callee-saved guard fired and
// how many walks it saw. A repair count of zero with a corrupted register still visible upstream means the walk is
// not what lost it.
extern "C" unsigned long long TW2_CalleeSavedRepairs() {
  return g_callee_saved_repairs.load(std::memory_order_relaxed);
}

extern "C" unsigned long long TW2_CalleeSavedCalls() {
  return g_callee_saved_calls.load(std::memory_order_relaxed);
}

extern "C" void Tw2SetUncompiledTarget(uint32_t target) { t_target = target; }

extern "C" void Tw2InterpretUncompiledCall(PPCContext& ctx, uint8_t* base) {
  const uint32_t target = t_target;
  t_target = 0;
  if (base == nullptr || target < kCodeLo || target >= kCodeHi) {
    if (!Census723Off()) g_c723_entry_outside.fetch_add(1, std::memory_order_relaxed);
    ctx.r3.u64 = 0;
    return;
  }
  // tw2de (2026-12-15): the target itself is a kernel import stub. Run the import; its own return goes to ctx.lr,
  // which is the address the caller of the skipped call expects to come back to.
  if (ImportFn import = ImportStubAt(target)) {
    if (!Census723Off()) g_c723_entry_import.fetch_add(1, std::memory_order_relaxed);
    import(ctx, base);
    return;
  }
  const uint32_t return_pc = static_cast<uint32_t>(ctx.lr);
  uint32_t pc = target;
  g_interpreted.fetch_add(1, std::memory_order_relaxed);

  // tw2de (2026-12-18): the walk runs on the live context, so whatever the interpreted function leaves in r1 and
  // r13-r31 is what the caller of the skipped call goes on using. The PowerPC ABI says a callee preserves those
  // registers: a function that reaches its own epilogue restores them itself, so putting them back here changes
  // nothing, and a function that stops early (a give-up, a step limit, a tail branch into code that never comes back)
  // leaves a callee's working values where the caller's saved registers belong. Restoring unconditionally is
  // therefore correct on every path and repairs the corruption on the paths that need it, without having to know
  // which path was taken.
  //
  // r1 is in the set for the same reason: a give-up in the middle of a prologue leaves the stack pointer pushed by
  // the frame that never got popped, and every load and store the caller then makes is off by that frame.
  Tw2CalleeSavedGuard callee_saved(ctx);
  // census723: per-walk primary-op histogram (stack, flushed at exit) and
  // entry exposure to the interpreter's 32-bit GPR truncation (any of
  // r3-r12 whose high half is not the sign extension of its low half).
  uint32_t census_hist[64] = {};
  int census_step = 0;
  Census723WalkGuard census_guard(target, &census_step, census_hist);
  if (!Census723Off()) {
    bool high32 = false;
    for (int r = 3; r <= 12; ++r) {
      const uint64_t v = Reg(ctx, r).u64;
      if (v != uint64_t(int64_t(int32_t(uint32_t(v))))) high32 = true;
    }
    if (high32) g_c723_entry_high32.fetch_add(1, std::memory_order_relaxed);
  }
  Tw2ReservationGuard reservation_scope;

  for (int step = 0; step < kMaxSteps; ++step) {
    // work825: step > 0, so a function whose entry is the caller's return
    // address (call site immediately before the entry) still executes;
    // before this it returned at once with r3 untouched.
    if (step > 0 && pc == return_pc) {
      return;
    }
    if (pc < kCodeLo || pc >= kCodeHi || (pc & 3u) != 0u) {
      // work874: an unaligned pc (tagged vtable pointer, unmasked
      // CTR/LR) is an alignment fault on the console; executing the
      // shifted word stream is a guess, giving up is the designed
      // worst case.
      ReportGiveUp(pc, 0, 3, base, target);
      ctx.r3.u64 = 0;
      return;
    }
    const uint32_t inst = Load32(base, pc);
    const uint32_t op = (inst >> 26) & 0x3Fu;
    // work938: count the instruction once fetched. census_step was the loop
    // variable, so every walk returning/giving up inside an instruction
    // (plain blr home, tail dispatch, unknown opcode) undercounted steps
    // by one against the op histogram, which counts that instruction.
    census_step = step + 1;
    if (!Census723Off()) ++census_hist[op];
    const int rd = int((inst >> 21) & 0x1Fu);
    const int ra = int((inst >> 16) & 0x1Fu);
    const int rb = int((inst >> 11) & 0x1Fu);
    const int32_t simm = int32_t(int16_t(inst & 0xFFFFu));
    const uint32_t uimm = inst & 0xFFFFu;
    uint32_t next = pc + 4;

    switch (op) {
      case 32:    // lwz
      case 33: {  // lwzu
        // work973: capture EA before the load, as ldu/lfsu already do.
        // Recomputing Gpr(ra)+simm after writing rd gave loaded+simm
        // when rd == ra instead of the update EA.
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        SetGpr(ctx, rd, Load32(base, ea));
        if (op == 33) SetGpr(ctx, ra, ea);
        break;
      }
      case 34:  // lbz
        SetGpr(ctx, rd, Load8(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm)));
        break;
      case 40:  // lhz
        SetGpr(ctx, rd, Load16(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm)));
        break;
      case 42:  // lha
        SetGpr(ctx, rd, uint32_t(int32_t(int16_t(Load16(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm))))));
        break;
      case 36:  // stw
        Store32(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm), Gpr(ctx, rd));
        break;
      case 37: {  // stwu (work973: captured EA, as stdu already does)
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        Store32(base, ea, Gpr(ctx, rd));
        SetGpr(ctx, ra, ea);
        break;
      }
      case 38:  // stb
        Store8(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm), uint8_t(Gpr(ctx, rd)));
        break;
      case 44:  // sth
        Store16(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm), uint16_t(Gpr(ctx, rd)));
        break;
      // tw2de (2026-12-15): the floating-point memory family. lfs/lfd read the guest's big-endian word and widen it to
      // the double the rest of the interpreter keeps in an FPR; stfs/stfd write it back the same way. Without these the
      // interpreter stopped at the first one it met (0x829F5224, lfs f1,64(r11)) and the call was skipped.
      case 48:  // lfs
      case 49: {  // lfsu
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        const float f = std::bit_cast<float>(Load32(base, ea));
        Fpr(ctx, rd).f64 = double(f);
        if (op == 49) SetGpr(ctx, ra, ea);
        break;
      }
      case 50:  // lfd
      case 51: {  // lfdu
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        const uint64_t bits = Load64(base, ea);
        Fpr(ctx, rd).f64 = std::bit_cast<double>(bits);
        if (op == 51) SetGpr(ctx, ra, ea);
        break;
      }
      // tw2de (2026-12-15): the doubleword family. The recompiler's own decoder reads primary 58 as ld/ldu and 62 as
      // std/stdu (codegen/ppc/opcode.cpp, the DS format), and every compiler-generated save or restore stub in this
      // image is made of them: the give-up in the 12:27 log is at 0x8286BE7C on word 0xFBA1FFE0, which is
      // `std r29,-8(r1)`, the first instruction of the save-GPR stub the recompiler calls __savegprlr_29. Without
      // these the interpreter stopped at the first stub it met and the call it was running returned 0, which is a
      // null handed back to the guest where a result belongs.
      case 58:    // ld / ldu / lwa
      case 62: {  // std / stdu
        // work723: DS low bits 3 (58) and 2/3 (62) are invalid forms, not
        // ld/ldu/std/stdu; give up instead of executing a guessed access.
        if (!Interp723Off() && ((op == 58 && (inst & 3u) == 3u) || (op == 62 && (inst & 3u) >= 2u))) {
          ReportGiveUp(pc, inst, 1, base, target);
          ctx.r3.u64 = 0;
          return;
        }
        const int32_t ds = int32_t(int16_t(inst & 0xFFFCu));
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(ds);
        if (op == 62) {
          Store64(base, ea, Reg(ctx, rd).u64);
        } else if (!Interp722Off() && (inst & 3u) == 2u) {  // lwa: word, sign-extended
          Reg(ctx, rd).u64 = uint64_t(int64_t(int32_t(Load32(base, ea))));
          NoteInterp722("lwa", pc, inst);
        } else {
          Reg(ctx, rd).u64 = Load64(base, ea);
        }
        if ((inst & 1u) != 0) SetGpr(ctx, ra, ea);  // ldu / stdu
        break;
      }
      case 52:  // stfs
      case 53: {  // stfsu
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        Store32(base, ea, std::bit_cast<uint32_t>(float(Fpr(ctx, rd).f64)));
        if (op == 53) SetGpr(ctx, ra, ea);
        break;
      }
      case 54:  // stfd
      case 55: {  // stfdu
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        Store64(base, ea, std::bit_cast<uint64_t>(Fpr(ctx, rd).f64));
        if (op == 55) SetGpr(ctx, ra, ea);
        break;
      }
      case 14:  // addi
        SetGpr(ctx, rd, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm));
        break;
      case 15:  // addis
        SetGpr(ctx, rd, (ra ? Gpr(ctx, ra) : 0) + (uint32_t(simm) << 16));
        break;
      case 24:  // ori
        SetGpr(ctx, ra, Gpr(ctx, rd) | uimm);
        break;
      case 25:  // oris
        SetGpr(ctx, ra, Gpr(ctx, rd) | (uimm << 16));
        break;
      case 26:  // xori
        SetGpr(ctx, ra, Gpr(ctx, rd) ^ uimm);
        break;
      case 27:  // xoris
        SetGpr(ctx, ra, Gpr(ctx, rd) ^ (uimm << 16));
        break;
      case 28:  // andi.
        SetGpr(ctx, ra, Gpr(ctx, rd) & uimm);
        SetCompare(ctx, 0, Gpr(ctx, ra), 0, true);
        break;
      case 29:  // andis.
        SetGpr(ctx, ra, Gpr(ctx, rd) & (uimm << 16));
        SetCompare(ctx, 0, Gpr(ctx, ra), 0, true);
        break;
      case 4: {  // VMX
        // tw2de (2026-12-19): only what the guest actually reaches. The function at 0x833C0D68 dispatches through a
        // table to blocks built from these seven instructions, and every call to it was being skipped at the first
        // one the interpreter did not know.
        const int vd = (inst >> 21) & 31, va = (inst >> 16) & 31, vb = (inst >> 11) & 31;
        const uint32_t vxo = inst & 0x7FFu;
        PPCVRegister& d = VecReg(ctx, vd);
        const PPCVRegister& a = VecReg(ctx, va);
        const PPCVRegister& b = VecReg(ctx, vb);
        PPCVRegister t;
        switch (vxo) {
          case 0x407:    // vcmpneb.
          case 0x507:    // vcmpnezb.
          case 0x547: {  // vcmpnezh.
            bool all = true, none = true;
            if (vxo == 0x547) {
              // work723: vcmpnezh. is compare-not-equal-OR-ZERO halfword,
              // like vcmpnezb. below; the zero term was missing, so equal
              // zero halfwords (a string terminator) compared false.
              bool zero_changed = false;
              for (int i = 0; i < 8; ++i) {
                const bool tr = Interp723Off() ? (a.u16[i] != b.u16[i])
                                               : (a.u16[i] == 0 || b.u16[i] == 0 || a.u16[i] != b.u16[i]);
                zero_changed = zero_changed || (tr && a.u16[i] == b.u16[i]);
                t.u16[i] = tr ? 0xFFFFu : 0x0000u;
                all = all && tr;
                none = none && !tr;
              }
              if (zero_changed) NoteInterp723("vcmpnezh zero", pc, inst);
            } else {
              const bool zero_counts = (vxo == 0x507);
              for (int i = 0; i < 16; ++i) {
                const bool tr = zero_counts ? (a.u8[i] == 0 || b.u8[i] == 0 || a.u8[i] != b.u8[i])
                                            : (a.u8[i] != b.u8[i]);
                t.u8[i] = tr ? 0xFFu : 0x00u;
                all = all && tr;
                none = none && !tr;
              }
            }
            d = t;
            PPCCRRegister& cr6 = CrField(ctx, 6);
            cr6.lt = all ? 1 : 0;
            cr6.gt = 0;
            cr6.eq = none ? 1 : 0;
            cr6.so = 0;
            break;
          }
          case 0x38C: {  // vspltisw
            const uint32_t raw = (inst >> 16) & 0x1Fu;
            const int32_t sim = int32_t(raw << 27) >> 27;
            for (int i = 0; i < 4; ++i) t.u32[i] = uint32_t(sim);
            d = t;
            break;
          }
          case 0x00C: {  // vmrghb
            Census723Vmx(a, b, 0);
            // sem723: compiled codegen is unpackhi_epi8(vB, vA) (host element
            // order reversed vs guest); head merged a.u8[0..7]/b.u8[0..7].
            // Escape tw2-no-sem723.txt restores head exactly.
            // work874: guest byte g lives at host u8[15-g] (the lvx/builder
            // convention), so guest merge-high interleaves host bytes
            // 15..8, not 0..7. The old form merged the guest low halves in
            // reverse order.
            for (int i = 0; i < 8; ++i) {
              if (Sem723Off()) { t.u8[i * 2] = a.u8[i]; t.u8[i * 2 + 1] = b.u8[i]; }
              else { t.u8[15 - i * 2] = a.u8[15 - i]; t.u8[14 - i * 2] = b.u8[15 - i]; }  // work874 form == sem723 unpackhi(vB,vA)
            }
            d = t;
            break;
          }
          case 0x10C: {  // vmrglb
            Census723Vmx(a, b, 1);
            // sem723: compiled codegen is unpacklo_epi8(vB, vA).
            for (int i = 0; i < 8; ++i) {
              if (Sem723Off()) { t.u8[i * 2] = a.u8[8 + i]; t.u8[i * 2 + 1] = b.u8[8 + i]; }
              else { t.u8[15 - i * 2] = a.u8[7 - i]; t.u8[14 - i * 2] = b.u8[7 - i]; }  // work874 form == sem723 unpacklo(vB,vA)
            }
            d = t;
            break;
          }
          case 0x340: {  // vaddshs
            for (int i = 0; i < 8; ++i) {
              int v = int(a.s16[i]) + int(b.s16[i]);
              if (v > 32767) v = 32767;
              if (v < -32768) v = -32768;
              t.s16[i] = int16_t(v);
            }
            d = t;
            break;
          }
          case 0x10E: {  // vpkshus
            Census723Vmx(a, b, 2);
            // sem723: compiled codegen is packus_epi16(vB, vA); head put vA
            // in the low half and vB in the high half (halves swapped).
            // work874: guest result bytes 0..7 pack vA guest halfwords
            // 0..7 (host s16[7..0] into host u8[15..8]); bytes 8..15 pack
            // vB likewise. The old form packed host order, swapping the
            // halves and reversing within each.
            for (int i = 0; i < 8; ++i) {
              if (Sem723Off()) {
                const int lo = int(a.s16[i]);
                const int hi = int(b.s16[i]);
                t.u8[i] = uint8_t(lo < 0 ? 0 : (lo > 255 ? 255 : lo));
                t.u8[i + 8] = uint8_t(hi < 0 ? 0 : (hi > 255 ? 255 : hi));
              } else {  // work874 form == sem723 packus(vB,vA)
                const int lo = int(a.s16[7 - i]);
                const int hi = int(b.s16[7 - i]);
                t.u8[15 - i] = uint8_t(lo < 0 ? 0 : (lo > 255 ? 255 : lo));
                t.u8[7 - i] = uint8_t(hi < 0 ? 0 : (hi > 255 ? 255 : hi));
              }
            }
            d = t;
            break;
          }
          default:
            ReportGiveUp(pc, inst, 1, base, target);
            ctx.r3.u64 = 0;
            return;
        }
        break;
      }
      case 7:  // mulli
        SetGpr(ctx, rd, Gpr(ctx, ra) * uint32_t(simm));  // work825: unsigned, was signed-overflow UB
        break;
      case 8:  // subfic (subi): XER[CA] is the carry out of ~rA + simm + 1
        if (!Interp722Off()) {
          const uint32_t ca_new =
              (uint64_t(~Gpr(ctx, ra)) + uint64_t(uint32_t(simm)) + 1u) > 0xFFFFFFFFull ? 1 : 0;
          Census723NoteIf(kC723SubficCa, ca_new != uint32_t(ctx.xer.ca));
          ctx.xer.ca = ca_new;
        }
        SetGpr(ctx, rd, uint32_t(simm) - Gpr(ctx, ra));
        break;
      // tw2de (2026-12-17): addic / addic. — the give-up in the 03:0x run.
      //
      // "uncompiled call: target 0x828BEEF0, stopped at 0x828B47F0 (word 0x356BFFFF op 13 unclassified ...)", and the
      // call was skipped: 0x828BEEF0 is a method of a texture object (its block reads 0x2800 x 0x200 x 0x200 at +4,
      // +8, +12), so the texture's own setup never ran. 0x356BFFFF is `addic. r11, r11, -1` — a decrement in a loop
      // that every compiler emits, and the interpreter had no case for primary 12 or 13. Both are added here, with the
      // carry XER[CA] holds for them, and the "." sets CR0.
      case 12:  // addic
      case 13: {  // addic.
        Census723NoteIf(kC723AddicRa0, ra == 0 && Gpr(ctx, 0) != 0);
        // sem723+interp723 (deduped, single site): addic/addic. read rA
        // unconditionally (only addi/addis treat RA=0 as literal 0;
        // compiled build_addic reads r0 too). Head semantics return only
        // with BOTH tw2-no-sem723.txt and tw2-no-interp723.txt present;
        // either escape alone leaves the other lane's fix live.
        const uint32_t a = (ra == 0 && Sem723Off() && Interp723Off()) ? 0u : Gpr(ctx, ra);
        if (!Interp723Off() && ra == 0 && a != 0) NoteInterp723("addic r0", pc, inst);
        const uint32_t b = uint32_t(simm);
        const uint64_t sum = uint64_t(a) + uint64_t(b);
        SetGpr(ctx, rd, uint32_t(sum));
        ctx.xer.ca = sum > 0xFFFFFFFFull ? 1 : 0;
        if (op == 13) {
          SetCompare(ctx, 0, uint32_t(sum), 0, true);
        }
        break;
      }
      case 20: {  // rlwimi
        const int sh = (inst >> 11) & 0x1Fu;
        const int mb = (inst >> 6) & 0x1Fu;
        const int me = (inst >> 1) & 0x1Fu;
        const uint32_t mask = RotlMask(0xFFFFFFFFu, sh, mb, me);
        if (!Interp722Off()) {
          const uint32_t mask_old = RotlMaskOld722(0xFFFFFFFFu, sh, mb, me);
          const uint32_t res_old = (Gpr(ctx, ra) & ~mask_old) |
                                   (RotlMaskOld722(Gpr(ctx, rd), sh, mb, me) & mask_old);
          const uint32_t res_new = (Gpr(ctx, ra) & ~mask) | (RotlMask(Gpr(ctx, rd), sh, mb, me) & mask);
          Census723NoteIf(kC723Rlwimi, res_old != res_new);
        }
        SetGpr(ctx, ra, (Gpr(ctx, ra) & ~mask) | (RotlMask(Gpr(ctx, rd), sh, mb, me) & mask));
        RecordCr0(ctx, inst, Gpr(ctx, ra));
        break;
      }
      case 23: {  // rlwnm rA,rS,rB,mb,me: source is rS (rd field), shift is rB
        const int mb = (inst >> 6) & 0x1Fu;
        const int me = (inst >> 1) & 0x1Fu;
        if (Interp722Off()) {
          SetGpr(ctx, ra, RotlMask(Gpr(ctx, ra), int(Gpr(ctx, rd) & 31u), mb, me));
        } else {
          // work722 D2: head read the shift from the source register and
          // rotated the destination register.
          // work903: note only on real divergence from head semantics;
          // result != old rA fired (and counted census rlwnm) even where
          // head and corrected results agree.
          const uint32_t head = RotlMaskOld722(Gpr(ctx, ra), int(Gpr(ctx, rd) & 31u), mb, me);
          SetGpr(ctx, ra, RotlMask(Gpr(ctx, rd), int(Gpr(ctx, rb) & 31u), mb, me));
          if (Gpr(ctx, ra) != head) NoteInterp722("rlwnm", pc, inst);
        }
        RecordCr0(ctx, inst, Gpr(ctx, ra));
        break;
      }
      case 46: {  // lmw
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        for (int r = rd; r < 32; ++r) {
          SetGpr(ctx, r, Load32(base, ea + uint32_t((r - rd) * 4)));
        }
        break;
      }
      case 47: {  // stmw
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm);
        for (int r = rd; r < 32; ++r) {
          Store32(base, ea + uint32_t((r - rd) * 4), Gpr(ctx, r));
        }
        break;
      }
      case 21: {  // rlwinm
        const int sh = (inst >> 11) & 0x1Fu;
        const int mb = (inst >> 6) & 0x1Fu;
        const int me = (inst >> 1) & 0x1Fu;
        if (!Interp722Off() &&
            RotlMaskOld722(Gpr(ctx, rd), sh, mb, me) != RotlMask(Gpr(ctx, rd), sh, mb, me)) {
          NoteInterp722("rlwinm mask", pc, inst);
        }
        SetGpr(ctx, ra, RotlMask(Gpr(ctx, rd), sh, mb, me));
        RecordCr0(ctx, inst, Gpr(ctx, ra));
        break;
      }
      case 11:  // cmpi (L bit: 64-bit compare)
        Census723NoteIf(kC723CmpLExec, ((inst >> 21) & 1u) != 0);
        if (!Interp722Off() && ((inst >> 21) & 1u) != 0) {
          PPCCRRegister& cr = CrField(ctx, (inst >> 23) & 7);
          const int64_t a = int64_t(Reg(ctx, ra).u64);
          cr.lt = a < simm ? 1 : 0;
          cr.gt = a > simm ? 1 : 0;
          cr.eq = a == simm ? 1 : 0;
          cr.so = ctx.xer.so;
        } else {
          SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), uint32_t(simm), true);
        }
        break;
      case 10:  // cmpli (L bit: 64-bit compare, UIMM zero-extended)
        Census723NoteIf(kC723CmpLExec, ((inst >> 21) & 1u) != 0);
        if (!Interp722Off() && ((inst >> 21) & 1u) != 0) {
          PPCCRRegister& cr = CrField(ctx, (inst >> 23) & 7);
          const uint64_t a = Reg(ctx, ra).u64;
          cr.lt = a < uimm ? 1 : 0;
          cr.gt = a > uimm ? 1 : 0;
          cr.eq = a == uimm ? 1 : 0;
          cr.so = ctx.xer.so;
        } else {
          SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), uimm, false);
        }
        break;
      case 18: {  // b
        const uint32_t li = inst & 0x03FFFFFCu;
        const uint32_t disp = (li & 0x02000000u) ? li - 0x04000000u : li;  // work825
        const uint32_t dest = (inst & 2u) ? disp : pc + disp;
        if (inst & 1u) {  // bl
          ctx.lr = next;
        }
        // tw2de (2026-12-15): the branch that ended the walk.
        //
        // The 20:0x run's single give-up is this interpreter reaching 0x833BF0D4 and stopping on 0x01010125, which is
        // not an instruction: that address is the import stub for RtlEnterCriticalSection, and the function the walk
        // started in calls it as part of its prologue work. An import stub is answered by its import, never decoded.
        if (ImportFn import = ImportStubAt(dest)) {
          const uint64_t saved_lr = ctx.lr;
          ctx.lr = (inst & 1u) ? uint64_t(next) : uint64_t(return_pc);
          import(ctx, base);
          ctx.lr = saved_lr;
          if ((inst & 1u) == 0) {
            return;  // a tail branch into the import: it has already returned to our caller
          }
          break;
        }
        if (TW2_LookupRecompiledFunc != nullptr && TW2_LookupRecompiledFunc(dest) != nullptr) {
          const uint64_t saved_lr = ctx.lr;
          ctx.lr = (inst & 1u) ? next : return_pc;
          CallCompiled(ctx, base, dest);
          ctx.lr = saved_lr;
          // tw2de (2026-12-18): the link bit decides what happens after the call. A plain b is a tail branch, so
          // the callee has already returned to our caller and the walk is over. A bl is a call: the function goes
          // on at the next instruction. Returning in both cases truncated every interpreted function at its first
          // call to compiled code, which is how an object comes back half built - the call runs, the rest of the
          // body never does, and the caller cannot tell.
          if ((inst & 1u) == 0) {
            return;  // a tail branch into compiled code: it has already returned to our caller
          }
          break;  // bl: carry on at next
        }
        next = dest;
        break;
      }
      case 16: {  // bc
        const int bo = (inst >> 21) & 0x1Fu;
        const int bi = (inst >> 16) & 0x1Fu;
        // v99: the full BO decode, so bdnz/bdz count down instead of testing a CR bit that nothing set.
        const bool take = BranchTaken(ctx, bo, bi);
        const uint32_t bd = inst & 0xFFFCu;
        const uint32_t disp = (bd & 0x8000u) ? bd - 0x10000u : bd;  // work825
        if (take) Census723BranchDest((inst & 2u) ? disp : pc + disp, true);
        if (take) {
          // work722 D5: bcl sets LR; head ignored the link bit, so the
          // callee's blr returned to whatever LR already held.
          if (!Interp722Off() && (inst & 1u) != 0) {
            // work903: divergence only if head's stale LR differed.
            if (ctx.lr != uint64_t(pc + 4u)) NoteInterp722("bcl link", pc, inst);
            ctx.lr = pc + 4u;
          }
          next = (inst & 2u) ? disp : pc + disp;
          // work723: a taken bc/bcl into an import stub or compiled body
          // dispatches like b/bl does; interpreting import-stub bytes gave
          // up with r3 = 0, and interpreting a compiled body risks the
          // same truncation the b case was fixed for.
          if (!Interp723Off()) {
            const bool link = (inst & 1u) != 0;
            if (ImportFn import = ImportStubAt(next)) {
              const uint64_t saved_lr = ctx.lr;
              ctx.lr = link ? uint64_t(pc + 4u) : uint64_t(return_pc);
              import(ctx, base);
              ctx.lr = saved_lr;
              NoteInterp723("bc import dispatch", pc, inst);
              if (!link) return;
              next = pc + 4u;
            } else if (TW2_LookupRecompiledFunc != nullptr && TW2_LookupRecompiledFunc(next) != nullptr) {
              const uint64_t saved_lr = ctx.lr;
              ctx.lr = link ? uint64_t(pc + 4u) : uint64_t(return_pc);
              CallCompiled(ctx, base, next);
              ctx.lr = saved_lr;
              NoteInterp723("bc compiled dispatch", pc, inst);
              if (!link) return;
              next = pc + 4u;
            }
          }
        }
        break;
      }
      // tw2de (2026-12-11, v99): the extended group lives under primary opcode 31, not 19.
      //
      // Everything from `or` down to `sthx` below was written for v97 and filed under `case 19:`, which is the primary
      // opcode of bclr/bcctr. Those XO numbers only ever occur under primary 31, so every arithmetic, logical and
      // indexed-load instruction in this interpreter fell through to `default:` and gave up. That is what the v98 log's
      // two give-ups are: `or r3,r9,r3` at 0x82D7D66C and `mtctr r11` at 0x82D78BD0, both already implemented a few
      // lines below and both unreachable. The two primaries share no XO that matters, so they share the block.
      //
      // v100: only bclr (16) and bcctr (528) are primary 19. mfspr and mtspr are primary 31 like the rest of this
      // group, and v99 guarded them with op == 19, which left the mtctr give-up in place. The encoding of the
      // instruction that gave up proves it: 0x7D6903A6 is mtctr r11, primary 31, XO 467, SPR field 9.
      case 19:
      case 31: {
        const uint32_t xo = (inst >> 1) & 0x3FFu;
        // work723: only bclr (16), bcctr (528) and isync (150) are primary
        // 19. The shared block never gated the rest on op == 31, so isync
        // (0x4C00012C) executed as stwcx. -- a store to Gpr(0)+Gpr(0) plus
        // CR0.eq = 1 -- and any other primary-19 word aliased an arithmetic
        // case. isync is a nop in this model; the rest give up cleanly.
        if (!Interp723Off() && op == 19 && xo != 16 && xo != 528) {
          if (xo == 150) {  // isync
            // work933: isync is the acquire half of the guest's lock
            // idiom (lwarx/stwcx. + isync); a nop lets later interpreted
            // loads/stores move before it on ARM64. Acquire fence.
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            NoteInterp723("isync nop", pc, inst);
            break;
          }
          ReportGiveUp(pc, inst, 1, base, target);
          ctx.r3.u64 = 0;
          return;
        }
        if (op == 19 && xo == 16) {  // bclr
          const int bo = (inst >> 21) & 0x1Fu;
          const int bi = (inst >> 16) & 0x1Fu;
          const bool take = BranchTaken(ctx, bo, bi);
          if (take) Census723BranchDest(uint32_t(ctx.lr), false);
          if (take) {
            next = uint32_t(ctx.lr);
            // work722 D5: blrl sets LR to the next instruction.
            if (!Interp722Off() && (inst & 1u) != 0) {
              if (ctx.lr != uint64_t(pc + 4u)) NoteInterp722("blrl link", pc, inst);  // work903
              ctx.lr = pc + 4u;
            }
            if (next == return_pc) return;
            // work723: blrl/bclr into an import stub or compiled body
            // dispatches like bctrl does, instead of interpreting stub
            // bytes (give-up, r3 = 0) or a compiled body.
            if (!Interp723Off()) {
              const bool link = (inst & 1u) != 0;
              if (ImportFn import = ImportStubAt(next)) {
                const uint64_t saved_lr = ctx.lr;
                ctx.lr = link ? uint64_t(pc + 4u) : uint64_t(return_pc);
                import(ctx, base);
                ctx.lr = saved_lr;
                NoteInterp723("bclr import dispatch", pc, inst);
                if (!link) return;
                next = pc + 4u;
              } else if (TW2_LookupRecompiledFunc != nullptr && TW2_LookupRecompiledFunc(next) != nullptr) {
                const uint64_t saved_lr = ctx.lr;
                ctx.lr = link ? uint64_t(pc + 4u) : uint64_t(return_pc);
                CallCompiled(ctx, base, next);
                ctx.lr = saved_lr;
                NoteInterp723("bclr compiled dispatch", pc, inst);
                if (!link) return;
                next = pc + 4u;
              }
            }
          }
        } else if (op == 19 && xo == 528) {  // bcctr
          // work722 D5: bcctr is conditional (BO/BI); head always took it.
          if (!Interp722Off() &&
              !BranchTaken(ctx, int((inst >> 21) & 0x1Fu), int((inst >> 16) & 0x1Fu))) {
            NoteInterp722("bcctr not taken", pc, inst);
            break;
          }
          next = ctx.ctr.u32;
          if (next == return_pc) return;
          // tw2de (2026-12-18): bctrl sets the link bit and bctr does not, and the two need different answers.
          // bctr is a tail call: the callee returns straight to our caller, so its lr is return_pc and the walk is
          // over. bctrl is a call: the callee returns to pc+4 and the function carries on there. Treating both as
          // tail calls ended the walk at every virtual call an interpreted function made, and handed the callee the
          // wrong return address as well.
          const bool link = (inst & 1u) != 0;
          const uint32_t after = pc + 4u;
          if (ImportFn import = ImportStubAt(next)) {
            const uint64_t saved_lr = ctx.lr;
            ctx.lr = link ? uint64_t(after) : uint64_t(return_pc);
            import(ctx, base);
            // work938: bctrl leaves LR = after, as bl/bcl/blrl dispatch
            // already restore; restoring the pre-call LR made a following
            // mflr read the caller's return address instead of after.
            ctx.lr = link ? uint64_t(after) : saved_lr;
            if (!link) return;
            next = after;
            break;
          }
          if (TW2_LookupRecompiledFunc != nullptr && TW2_LookupRecompiledFunc(next) != nullptr) {
            const uint64_t saved_lr = ctx.lr;
            ctx.lr = link ? uint64_t(after) : uint64_t(return_pc);
            CallCompiled(ctx, base, next);
            ctx.lr = link ? uint64_t(after) : saved_lr;  // work938: see above
            if (!link) return;
            next = after;
            break;
          }
          // work723: bctrl to a target we interpret: LR must be pc+4 or the
          // callee's blr returns to the stale LR (usually return_pc) and
          // the rest of the caller never runs. The import/compiled paths
          // above set it; this fallthrough did not. bctr leaves LR alone.
          if (!Interp723Off() && link) {
            if (ctx.lr != uint64_t(after)) NoteInterp723("bctrl lr", pc, inst);  // work938: no divergence if already after
            ctx.lr = after;
          }
        } else if (!Interp723Off() && op == 31 &&
                   (xo == 598 || xo == 854 || xo == 86 || xo == 54 || xo == 470 || xo == 982 || xo == 278 ||
                    xo == 246)) {
          // work723: sync / eieio / dcbf / dcbst / dcbi / icbi / dcbt /
          // dcbtst; before, each one gave up mid-function with r3 = 0
          // after whatever side effects preceded it.
          // work933: coherent host memory makes the cache ops nops, but
          // coherence is not ordering. sync is the guest's full barrier
          // (the release half of its lock/flag idioms: data store, sync,
          // flag store) and eieio orders its device/guarded accesses;
          // as nops, the relaxed interpreted loads/stores around them
          // could become visible out of order on ARM64, so a peer guest
          // thread could see the flag before the data it publishes.
          // Fence them (eieio at acq_rel: stronger than the console's,
          // these are rare in a walk); cache ops stay nops.
          if (xo == 598)  // sync
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
          else if (xo == 854)  // eieio
            __atomic_thread_fence(__ATOMIC_ACQ_REL);
          NoteInterp723("sync/cache nop", pc, inst);
        } else if (xo == 339) {  // mfspr
          const int spr = ((inst >> 16) & 0x1Fu) | ((inst >> 6) & 0x3E0u);
          if (spr == 8) SetGpr(ctx, rd, uint32_t(ctx.lr));
          else if (spr == 9) SetGpr(ctx, rd, ctx.ctr.u32);
          else { ReportGiveUp(pc, inst, 1, base, target); ctx.r3.u64 = 0; return; }
        } else if (xo == 467) {  // mtspr
          const int spr = ((inst >> 16) & 0x1Fu) | ((inst >> 6) & 0x3E0u);
          if (spr == 8) ctx.lr = Gpr(ctx, rd);
          else if (spr == 9) ctx.ctr.u32 = Gpr(ctx, rd);
          else { ReportGiveUp(pc, inst, 1, base, target); ctx.r3.u64 = 0; return; }
        } else if (xo == 20) {  // lwarx (work722 D3: indexed RA=0 is literal 0, below too)
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          if (!Census723Off()) {
            g_c723_lwarx.fetch_add(1, std::memory_order_relaxed);
            t_c723_res_ea = (ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb);
            t_c723_res_valid = true;
          }
          // work819: the reservation IS modelled. The old shape (byte-wise
          // load, byte-wise store, stwcx. always succeeding) assumed one
          // guest thread on this path, but any guest thread can enter the
          // interpreter while others run compiled code on the same
          // refcount/lock word: two increments both loaded N, both stored
          // N+1, both reported success (harness sync819: ~40% of 1.6M
          // increments lost). Atomic host-word load + reservation here,
          // CAS in stwcx. below. EA is (ra==0 ? 0 : rA) + rB, as PPC.
          const uint32_t ea = (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb);
          if ((reinterpret_cast<uintptr_t>(base + ea) & 3u) == 0u) {
            const uint32_t host = __atomic_load_n(
                reinterpret_cast<const uint32_t*>(base + ea), __ATOMIC_ACQUIRE);
            t_reservation_addr = ea;
            t_reservation_host = host;
            t_reservation_valid = true;
            SetGpr(ctx, rd, __builtin_bswap32(host));
          } else {
            t_reservation_valid = false;
            SetGpr(ctx, rd, Load32(base, ea));
          }
        } else if (xo == 150) {  // stwcx.
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          if (!Census723Off()) {
            g_c723_stwcx.fetch_add(1, std::memory_order_relaxed);
            const uint32_t ea723 = (ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb);
            if (!t_c723_res_valid || t_c723_res_ea != ea723)
              g_c723_stwcx_no_res.fetch_add(1, std::memory_order_relaxed);
            t_c723_res_valid = false;
          }
          const uint32_t ea = (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb);
          bool ok = false;
          if (t_reservation_valid && (ea >> 7) != (t_reservation_addr >> 7)) {
            ok = false;  // work874: reserved a different granule; no store
          } else if ((reinterpret_cast<uintptr_t>(base + ea) & 3u) == 0u) {
            uint32_t* hostp = reinterpret_cast<uint32_t*>(base + ea);
            if (t_reservation_valid && t_reservation_addr == ea) {
              uint32_t expected = t_reservation_host;
              ok = __atomic_compare_exchange_n(
                  hostp, &expected, __builtin_bswap32(Gpr(ctx, rd)), false,
                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            } else {
              // No reservation recorded by the interpreter (set in
              // compiled code, or none): keep the old always-success
              // answer, but as one atomic store, never byte-wise.
              __atomic_store_n(hostp, __builtin_bswap32(Gpr(ctx, rd)),
                               __ATOMIC_RELEASE);
              ok = true;
            }
          } else {
            Store32(base, ea, Gpr(ctx, rd));
            ok = true;
          }
          t_reservation_valid = false;  // stwcx. clears it either way
          PPCCRRegister& cr0 = CrField(ctx, 0);
          cr0.lt = 0;
          cr0.gt = 0;
          cr0.eq = ok ? 1 : 0;
          cr0.so = ctx.xer.so;
        } else if (xo == 444) {  // or / mr
          SetGpr(ctx, ra, Gpr(ctx, rd) | Gpr(ctx, rb));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 28) {  // and
          SetGpr(ctx, ra, Gpr(ctx, rd) & Gpr(ctx, rb));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 316) {  // xor
          SetGpr(ctx, ra, Gpr(ctx, rd) ^ Gpr(ctx, rb));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 124) {  // nor
          SetGpr(ctx, ra, ~(Gpr(ctx, rd) | Gpr(ctx, rb)));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 266 || xo == 778) {  // add / addo (work903 OE)
          // work903: the OE bit is xo bit 9, so addo/subfo/mullwo never
          // matched the plain cases and gave up mid-function (r3=0); the
          // census oe-exec class could never fire either. Result is the
          // plain result; OE additionally sets XER[OV], and XER[SO]
          // sticks. OV/SO update before RecordCr0 so CR0[SO] copies the
          // new SO, as on the console.
          Census723NoteIf(kC723OeExec, (inst & 0x400u) != 0);
          const int64_t full = int64_t(int32_t(Gpr(ctx, ra))) + int64_t(int32_t(Gpr(ctx, rb)));
          SetGpr(ctx, rd, Gpr(ctx, ra) + Gpr(ctx, rb));
          if ((inst & 0x400u) != 0) {
            ctx.xer.ov = (full < int64_t(INT32_MIN) || full > int64_t(INT32_MAX)) ? 1 : 0;
            if (ctx.xer.ov) ctx.xer.so = 1;
          }
          RecordCr0(ctx, inst, Gpr(ctx, rd));
        } else if (xo == 40 || xo == 552) {  // subf / subfo
          Census723NoteIf(kC723OeExec, (inst & 0x400u) != 0);
          const int64_t full = int64_t(int32_t(Gpr(ctx, rb))) - int64_t(int32_t(Gpr(ctx, ra)));
          SetGpr(ctx, rd, Gpr(ctx, rb) - Gpr(ctx, ra));
          if ((inst & 0x400u) != 0) {
            ctx.xer.ov = (full < int64_t(INT32_MIN) || full > int64_t(INT32_MAX)) ? 1 : 0;
            if (ctx.xer.ov) ctx.xer.so = 1;
          }
          RecordCr0(ctx, inst, Gpr(ctx, rd));
        } else if (xo == 235 || xo == 747) {  // mullw / mullwo
          Census723NoteIf(kC723OeExec, (inst & 0x400u) != 0);
          // tw2de (2026-12-19): this was keyed on 232, which is not an opcode. mullw's XO is 235, so the case never
          // matched, every walk that reached a mullw gave up, and the call was skipped with r3 = 0. The b343a6b run
          // gave up 6515 times at 0x833C0D90, the word 0x7D6741D6, which is mullw r11,r7,r8.
          const int64_t full = int64_t(int32_t(Gpr(ctx, ra))) * int64_t(int32_t(Gpr(ctx, rb)));
          SetGpr(ctx, rd, Gpr(ctx, ra) * Gpr(ctx, rb));  // work825: unsigned, was signed-overflow UB
          if ((inst & 0x400u) != 0) {  // work903 mullwo
            ctx.xer.ov = (full < int64_t(INT32_MIN) || full > int64_t(INT32_MAX)) ? 1 : 0;
            if (ctx.xer.ov) ctx.xer.so = 1;
          }
          RecordCr0(ctx, inst, Gpr(ctx, rd));
        } else if (xo == 24) {  // slw (work722 D4: count is 6 bits; >=32 gives 0)
          const uint32_t n = Gpr(ctx, rb) & 63u;
          // work903: divergence is head result (shift n&31) != 0, not
          // merely source != 0 (0x80000000 << 1 is 0 either way).
          Census723NoteIf(kC723Shift32, n >= 32u && (Gpr(ctx, rd) << (n & 31u)) != 0);
          SetGpr(ctx, ra, (!Interp722Off() && n >= 32u) ? 0u : Gpr(ctx, rd) << (n & 31u));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 536) {  // srw
          const uint32_t n = Gpr(ctx, rb) & 63u;
          Census723NoteIf(kC723Shift32, n >= 32u && (Gpr(ctx, rd) >> (n & 31u)) != 0);  // work903
          SetGpr(ctx, ra, (!Interp722Off() && n >= 32u) ? 0u : Gpr(ctx, rd) >> (n & 31u));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 792) {  // sraw (>=32: sign fill; CA = shifted-out 1 bits)
          const uint32_t n = Gpr(ctx, rb) & 63u;
          const int32_t v = int32_t(Gpr(ctx, rd));
          if (!Interp722Off() && n >= 32u) {
            const uint32_t result = v < 0 ? 0xFFFFFFFFu : 0u;
            const uint32_t ca = v < 0 ? 1 : 0;  // every bit shifted out, a negative operand has 1 bits among them
            // work903: note only where head (shift n&31, CA untouched)
            // actually differs; v=0/n=32 agreed yet counted divergence.
            if (result != uint32_t(v >> (n & 31u)) || ca != uint32_t(ctx.xer.ca))
              NoteInterp722("sraw>=32", pc, inst);
            SetGpr(ctx, ra, result);
            ctx.xer.ca = ca;
          } else {
            SetGpr(ctx, ra, uint32_t(v >> (n & 31u)));
            if (!Interp722Off()) {
              const uint32_t sh = n & 31u;
              // work903: CA from the captured source v, not Gpr(rd)
              // reread after the write -- with ra==rd that is the result
              // (sraw r6,r6,r7, r6=-3, shift 1: result -2 has bit0=0,
              // so CA came out 0 instead of 1).
              ctx.xer.ca = (v < 0 && sh != 0 && (uint32_t(v) & ((1u << sh) - 1u)) != 0) ? 1 : 0;
            }
          }
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 824) {  // srawi
          // tw2de (2026-12-19): the next instruction on the same path that mullw stopped (0x833C0DD0,
          // srawi r6,r10,4). The shift count is the instruction's SH field, not a register.
          const uint32_t sh = (inst >> 11) & 0x1Fu;
          const uint32_t src = Gpr(ctx, rd);  // work903: capture before write (ra==rd alias, see sraw)
          SetGpr(ctx, ra, uint32_t(int32_t(src) >> sh));
          if (!Interp722Off()) {
            ctx.xer.ca = (int32_t(src) < 0 && sh != 0 && (src & ((1u << sh) - 1u)) != 0) ? 1 : 0;
          }
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 1014 || xo == 502) {  // dcbz / dcbzl
          // tw2de (2026-12-19): the Xenon's data cache line is 128 bytes and both forms zero one block; the bit that
          // separates dcbzl from dcbz shows up in this 10-bit field as the 512. The case at 0x833C2870 of the function
          // at 0x833C0D68 uses eight of them in a row to clear a buffer, which is why the whole call was skipped.
          const uint32_t ea_raw = (ra ? Gpr(ctx, ra) : 0) + Gpr(ctx, rb);
          // work722 D6: the block is the aligned 128 bytes containing EA.
          const uint32_t ea = Interp722Off() ? ea_raw : (ea_raw & ~127u);
          if (ea != ea_raw) NoteInterp722("dcbz align", pc, inst);
          if (base != nullptr) {
            for (uint32_t i = 0; i < 128; ++i) Store8(base, ea + i, 0);  // work874
          }
        } else if (xo == 26) {  // cntlzw
          uint32_t v = Gpr(ctx, rd);
          int n = 0;
          while (n < 32 && ((v >> (31 - n)) & 1u) == 0) ++n;
          SetGpr(ctx, ra, uint32_t(n));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 954) {  // extsb
          SetGpr(ctx, ra, uint32_t(int32_t(int8_t(Gpr(ctx, rd)))));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 922) {  // extsh
          SetGpr(ctx, ra, uint32_t(int32_t(int16_t(Gpr(ctx, rd)))));
          RecordCr0(ctx, inst, Gpr(ctx, ra));
        } else if (xo == 0) {  // cmp (L bit: 64-bit)
          Census723NoteIf(kC723CmpLExec, ((inst >> 21) & 1u) != 0);
          if (!Interp722Off() && ((inst >> 21) & 1u) != 0) {
            PPCCRRegister& cr = CrField(ctx, (inst >> 23) & 7);
            const int64_t a = int64_t(Reg(ctx, ra).u64), b = int64_t(Reg(ctx, rb).u64);
            cr.lt = a < b ? 1 : 0; cr.gt = a > b ? 1 : 0; cr.eq = a == b ? 1 : 0; cr.so = ctx.xer.so;
          } else {
            SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), Gpr(ctx, rb), true);
          }
        } else if (xo == 32) {  // cmpl (L bit: 64-bit)
          Census723NoteIf(kC723CmpLExec, ((inst >> 21) & 1u) != 0);
          if (!Interp722Off() && ((inst >> 21) & 1u) != 0) {
            PPCCRRegister& cr = CrField(ctx, (inst >> 23) & 7);
            const uint64_t a = Reg(ctx, ra).u64, b = Reg(ctx, rb).u64;
            cr.lt = a < b ? 1 : 0; cr.gt = a > b ? 1 : 0; cr.eq = a == b ? 1 : 0; cr.so = ctx.xer.so;
          } else {
            SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), Gpr(ctx, rb), false);
          }
        } else if (xo == 23) {  // lwzx
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          SetGpr(ctx, rd, Load32(base, (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb)));
        } else if (xo == 151) {  // stwx
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          Store32(base, (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb), Gpr(ctx, rd));
        } else if (xo == 87) {  // lbzx
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          SetGpr(ctx, rd, Load8(base, (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb)));
        } else if (xo == 215) {  // stbx
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          Store8(base, (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb), uint8_t(Gpr(ctx, rd)));
        } else if (xo == 279) {  // lhzx
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          SetGpr(ctx, rd, Load16(base, (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb)));
        } else if (xo == 407) {  // sthx
          Census723NoteIf(kC723Ra0, ra == 0 && Gpr(ctx, 0) != 0);
          Store16(base, (Interp722Off() || ra ? Gpr(ctx, ra) : 0u) + Gpr(ctx, rb), uint16_t(Gpr(ctx, rd)));
        } else {
          ReportGiveUp(pc, inst, 1, base, target);
          ctx.r3.u64 = 0;
          return;
        }
        break;
      }
      default:
        ReportGiveUp(pc, inst, 1, base, target);
        ctx.r3.u64 = 0;
        return;
    }
    pc = next;
  }
  // work938: the 2048th instruction may have branched home (b/bc to
  // return_pc reach the loop top only via pc = next; blr/bcctr home return
  // inside their cases). That walk returned; it did not hit the step limit,
  // and zeroing r3 discarded its result. A next pc outside the window is
  // likewise a pc-outside give-up, not a step-limit one.
  if (pc == return_pc) return;
  ReportGiveUp(pc, 0, (pc < kCodeLo || pc >= kCodeHi || (pc & 3u) != 0u) ? 3 : 2, base, target);
  ctx.r3.u64 = 0;
}

extern "C" const char* Tw2UncompiledCallLine() {
  thread_local char line[1500];  // work819 thread_local; census723 1400 + [interp723] field (work724 fold)
  const int reason = g_giveup_reason.load(std::memory_order_relaxed);
  const char* why = reason == 1 ? "not an instruction this interpreter runs"
                    : reason == 2 ? "hit the step limit"
                    : reason == 3 ? "pc left the code window"
                                  : "none yet";
  std::snprintf(line, sizeof(line),
                "uncompiled calls run by the interpreter: %llu, given up: %llu, [interp722] corrections: %llu, "
                "[interp723] corrections: %llu | last give-up at 0x%08X, instruction 0x%08X, %s",
                g_interpreted.load(std::memory_order_relaxed), g_gave_up.load(std::memory_order_relaxed),
                g_interp722_fixes.load(std::memory_order_relaxed),
                g_interp723_fixes.load(std::memory_order_relaxed),
                g_giveup_pc.load(std::memory_order_relaxed), g_giveup_inst.load(std::memory_order_relaxed), why);
  // census723 summary: div = head-vs-corrected result differed; exec =
  // executed only. Zero across a full gameplay session closes that class
  // for that scene; any div > 0 proves head miscomputed live there.
  if (!Census723Off()) {
    unsigned long long distinct_t = 0, distinct_g = 0, top_walks = 0;
    uint32_t top_target = 0;
    {
      Census723Lock lock;
      for (auto& e : g_c723_targets) if (e.target != 0) {
        ++distinct_t;
        if (e.walks > top_walks) { top_walks = e.walks; top_target = e.target; }
      }
      for (auto& e : g_c723_giveups) if (e.reason >= 0) ++distinct_g;
    }
    auto C = [](int cls) { return g_c723_class[cls].load(std::memory_order_relaxed); };
    const size_t used = std::strlen(line);
    std::snprintf(line + used, sizeof(line) - used,
                  " | [census723] entry import %llu outside %llu distinct-targets %llu(+%llu ovf) top 0x%08X x%llu "
                  "steps total %llu max %llu buckets %llu/%llu/%llu/%llu/%llu/%llu high32-entry %llu | "
                  "div rlwinm %llu rlwimi %llu rlwnm %llu ra0 %llu shift32 %llu link %llu bcctr-notaken %llu "
                  "dcbz %llu rc-cr0 %llu subfic-ca %llu vmx %llu/%llu addic-ra0 %llu | "
                  "exec lwa %llu cmpL %llu oe %llu | bc dest imp/comp/other %llu/%llu/%llu bclr %llu/%llu/%llu | "
                  "lwarx %llu stwcx %llu stwcx-no-res %llu | giveup distinct %llu(+%llu ovf) | "
                  "ops vmx4 %llu bc16 %llu b18 %llu x19 %llu rot20/21/23 %llu/%llu/%llu x31 %llu lwz32 %llu stw36 %llu",
                  g_c723_entry_import.load(std::memory_order_relaxed),
                  g_c723_entry_outside.load(std::memory_order_relaxed), distinct_t,
                  g_c723_target_overflow.load(std::memory_order_relaxed), top_target, top_walks,
                  g_c723_steps_total.load(std::memory_order_relaxed),
                  g_c723_steps_max.load(std::memory_order_relaxed),
                  g_c723_step_bucket[0].load(std::memory_order_relaxed),
                  g_c723_step_bucket[1].load(std::memory_order_relaxed),
                  g_c723_step_bucket[2].load(std::memory_order_relaxed),
                  g_c723_step_bucket[3].load(std::memory_order_relaxed),
                  g_c723_step_bucket[4].load(std::memory_order_relaxed),
                  g_c723_step_bucket[5].load(std::memory_order_relaxed),
                  g_c723_entry_high32.load(std::memory_order_relaxed),
                  C(kC723Rlwinm), C(kC723Rlwimi), C(kC723Rlwnm), C(kC723Ra0), C(kC723Shift32),
                  C(kC723Link), C(kC723BcctrNotTaken), C(kC723Dcbz), C(kC723RcCr0), C(kC723SubficCa),
                  C(kC723VmxDiv), g_c723_vmx_exec.load(std::memory_order_relaxed), C(kC723AddicRa0),
                  C(kC723LwaExec), C(kC723CmpLExec), C(kC723OeExec),
                  g_c723_bc_import.load(std::memory_order_relaxed),
                  g_c723_bc_compiled.load(std::memory_order_relaxed),
                  g_c723_bc_other.load(std::memory_order_relaxed),
                  g_c723_bclr_import.load(std::memory_order_relaxed),
                  g_c723_bclr_compiled.load(std::memory_order_relaxed),
                  g_c723_bclr_other.load(std::memory_order_relaxed),
                  g_c723_lwarx.load(std::memory_order_relaxed),
                  g_c723_stwcx.load(std::memory_order_relaxed),
                  g_c723_stwcx_no_res.load(std::memory_order_relaxed), distinct_g,
                  g_c723_giveup_overflow.load(std::memory_order_relaxed),
                  g_c723_hist[4].load(std::memory_order_relaxed),
                  g_c723_hist[16].load(std::memory_order_relaxed),
                  g_c723_hist[18].load(std::memory_order_relaxed),
                  g_c723_hist[19].load(std::memory_order_relaxed),
                  g_c723_hist[20].load(std::memory_order_relaxed),
                  g_c723_hist[21].load(std::memory_order_relaxed),
                  g_c723_hist[23].load(std::memory_order_relaxed),
                  g_c723_hist[31].load(std::memory_order_relaxed),
                  g_c723_hist[32].load(std::memory_order_relaxed),
                  g_c723_hist[36].load(std::memory_order_relaxed));
  }
  return line;
}
