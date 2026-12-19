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

using RecompFunc = void (*)(PPCContext*, uint8_t*);
extern "C" RecompFunc TW2_LookupRecompiledFunc(uint32_t guest_addr) __attribute__((weak));

// tw2de (2026-12-15): the import stubs the walk can branch into, from src/tw2_import_stubs.cpp. Weak so a target that
// does not build that file still links; the walk then behaves exactly as it did before.
using ImportFn = void (*)(PPCContext&, uint8_t*);
extern "C" ImportFn Tw2ImportStubFor(uint32_t address) __attribute__((weak));

inline ImportFn ImportStubAt(uint32_t address) {
  return Tw2ImportStubFor != nullptr ? Tw2ImportStubFor(address) : nullptr;
}

inline uint32_t Load32(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t Load16(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

inline void Store32(uint8_t* base, uint32_t addr, uint32_t v) {
  uint8_t* p = base + addr;
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

inline void Store16(uint8_t* base, uint32_t addr, uint16_t v) {
  uint8_t* p = base + addr;
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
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

uint32_t RotlMask(uint32_t v, int sh, int mb, int me) {
  const int shl = sh & 31;
  const uint32_t rot = shl == 0 ? v : ((v << shl) | (v >> (32 - shl)));
  uint32_t mask = 0;
  for (int i = 0; i < 32; ++i) {
    const int b = (i + shl) & 31;  // bit position in the rotated value
    const bool in_range = (mb <= me) ? (i >= mb && i <= me) : (i >= mb || i <= me);
    if (in_range) mask |= (1u << b);
  }
  return rot & mask;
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
    case 58: return "ld/ldu";
    case 59: return "psq_stu";
    case 62: return "std/stdu";
    case 63: return "extended FP";
    default: return "unclassified";
  }
}

// tw2de (2026-12-19): name the first few *distinct* stopping points, not the first few occurrences. One missing
// opcode gives up thousands of times at the same word, which used to spend the whole allowance on one address and
// leave any second gap in the same run unnamed. A duplicate line under a race is harmless.
struct GiveUpSeen {
  std::atomic<uint32_t> words[6];
  std::atomic<int> count{0};
  GiveUpSeen() {
    for (auto& w : words) w.store(0xFFFFFFFFu);
  }
};

bool ShouldReportGiveUp(uint32_t inst) {
  static GiveUpSeen seen;
  for (auto& w : seen.words) {
    if (w.load(std::memory_order_relaxed) == inst) return false;
  }
  const int slot = seen.count.fetch_add(1, std::memory_order_relaxed);
  if (slot >= 6) return false;
  seen.words[slot].store(inst, std::memory_order_relaxed);
  return true;
}

void ReportGiveUp(uint32_t pc, uint32_t inst, int reason, const uint8_t* base, uint32_t target) {
  g_giveup_pc.store(pc, std::memory_order_relaxed);
  g_giveup_inst.store(inst, std::memory_order_relaxed);
  g_giveup_reason.store(reason, std::memory_order_relaxed);
  const unsigned long long give_up_n = g_gave_up.fetch_add(1, std::memory_order_relaxed) + 1;
  if (ShouldReportGiveUp(inst)) {
    // tw2de (2026-12-13, v105): both byte orders and the primary opcode, because the phone log's
    // "instruction 0xFBA1FFE0 at 0x8286BE7C" is not the instruction the image has at that address under either
    // reading, and the helper it sits in is a save-register stub whose body is known. Printing the raw word,
    // the swapped word and the opcode of each settles which one the interpreter actually read, from the log
    // alone, with no second run to dump memory.
    const uint32_t swapped = __builtin_bswap32(inst);
    char around[128];
    around[0] = 0;
    if (base != nullptr && pc >= 0x1000u && pc < 0xF0000000u) {
      std::snprintf(around, sizeof(around), " | at pc %08X %08X %08X %08X", Load32(base, pc), Load32(base, pc + 4),
                    Load32(base, pc + 8), Load32(base, pc + 12));
    }
    char at_target[128];
    at_target[0] = 0;
    if (base != nullptr && target >= 0x1000u && target < 0xF0000000u) {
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
  uint32_t entry_r1;
  uint64_t nv[19];
  bool done;

  explicit Tw2CalleeSavedGuard(PPCContext& c) : ctx(c), entry_r1(uint32_t(c.r1.u32)), done(false) {
    nv[0] = c.r13.u64; nv[1] = c.r14.u64; nv[2] = c.r15.u64; nv[3] = c.r16.u64; nv[4] = c.r17.u64;
    nv[5] = c.r18.u64; nv[6] = c.r19.u64; nv[7] = c.r20.u64; nv[8] = c.r21.u64; nv[9] = c.r22.u64;
    nv[10] = c.r23.u64; nv[11] = c.r24.u64; nv[12] = c.r25.u64; nv[13] = c.r26.u64; nv[14] = c.r27.u64;
    nv[15] = c.r28.u64; nv[16] = c.r29.u64; nv[17] = c.r30.u64; nv[18] = c.r31.u64;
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
    if (r1_now != entry_r1) changed |= (1u << 19);
    ctx.r1.u32 = entry_r1;
    if (changed == 0) return;
    const unsigned long long n = g_callee_saved_repairs.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) {
      TW2_LOG(ANDROID_LOG_INFO, LOG_TAG,
              "interp guard: repair %llu of %llu walks, mask 0x%05X, r1 0x%08X -> 0x%08X, r31 0x%08X -> 0x%08X",
              n, g_callee_saved_calls.load(std::memory_order_relaxed), changed, r1_now, entry_r1, r31_now,
              uint32_t(nv[18]));
    }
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
    ctx.r3.u64 = 0;
    return;
  }
  // tw2de (2026-12-15): the target itself is a kernel import stub. Run the import; its own return goes to ctx.lr,
  // which is the address the caller of the skipped call expects to come back to.
  if (ImportFn import = ImportStubAt(target)) {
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

  for (int step = 0; step < kMaxSteps; ++step) {
    if (pc == return_pc) {
      return;
    }
    if (pc < kCodeLo || pc >= kCodeHi) {
      ReportGiveUp(pc, 0, 3, base, target);
      ctx.r3.u64 = 0;
      return;
    }
    const uint32_t inst = Load32(base, pc);
    const uint32_t op = (inst >> 26) & 0x3Fu;
    const int rd = int((inst >> 21) & 0x1Fu);
    const int ra = int((inst >> 16) & 0x1Fu);
    const int rb = int((inst >> 11) & 0x1Fu);
    const int32_t simm = int32_t(int16_t(inst & 0xFFFFu));
    const uint32_t uimm = inst & 0xFFFFu;
    uint32_t next = pc + 4;

    switch (op) {
      case 32:  // lwz
      case 33:  // lwzu
        SetGpr(ctx, rd, Load32(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm)));
        if (op == 33) SetGpr(ctx, ra, Gpr(ctx, ra) + uint32_t(simm));
        break;
      case 34:  // lbz
        SetGpr(ctx, rd, base[(ra ? Gpr(ctx, ra) : 0) + uint32_t(simm)]);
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
      case 37:  // stwu
        Store32(base, (ra ? Gpr(ctx, ra) : 0) + uint32_t(simm), Gpr(ctx, rd));
        SetGpr(ctx, ra, Gpr(ctx, ra) + uint32_t(simm));
        break;
      case 38:  // stb
        base[(ra ? Gpr(ctx, ra) : 0) + uint32_t(simm)] = uint8_t(Gpr(ctx, rd));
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
        const uint64_t bits = (uint64_t(Load32(base, ea)) << 32) | uint64_t(Load32(base, ea + 4));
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
      case 58:    // ld / ldu
      case 62: {  // std / stdu
        const int32_t ds = int32_t(int16_t(inst & 0xFFFCu));
        const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + uint32_t(ds);
        if (op == 62) {
          const uint64_t v = Reg(ctx, rd).u64;
          Store32(base, ea, uint32_t(v >> 32));
          Store32(base, ea + 4, uint32_t(v));
        } else {
          Reg(ctx, rd).u64 = (uint64_t(Load32(base, ea)) << 32) | uint64_t(Load32(base, ea + 4));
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
        const uint64_t bits = std::bit_cast<uint64_t>(Fpr(ctx, rd).f64);
        Store32(base, ea, uint32_t(bits >> 32));
        Store32(base, ea + 4, uint32_t(bits));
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
              for (int i = 0; i < 8; ++i) {
                const bool tr = a.u16[i] != b.u16[i];
                t.u16[i] = tr ? 0xFFFFu : 0x0000u;
                all = all && tr;
                none = none && !tr;
              }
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
            for (int i = 0; i < 8; ++i) {
              t.u8[i * 2] = a.u8[i];
              t.u8[i * 2 + 1] = b.u8[i];
            }
            d = t;
            break;
          }
          case 0x10C: {  // vmrglb
            for (int i = 0; i < 8; ++i) {
              t.u8[i * 2] = a.u8[8 + i];
              t.u8[i * 2 + 1] = b.u8[8 + i];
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
            for (int i = 0; i < 8; ++i) {
              const int lo = int(a.s16[i]);
              const int hi = int(b.s16[i]);
              t.u8[i] = uint8_t(lo < 0 ? 0 : (lo > 255 ? 255 : lo));
              t.u8[i + 8] = uint8_t(hi < 0 ? 0 : (hi > 255 ? 255 : hi));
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
        SetGpr(ctx, rd, uint32_t(int32_t(Gpr(ctx, ra)) * simm));
        break;
      case 8:  // subfic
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
        const uint32_t a = ra ? Gpr(ctx, ra) : 0u;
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
        SetGpr(ctx, ra, (Gpr(ctx, ra) & ~mask) | (RotlMask(Gpr(ctx, rd), sh, mb, me) & mask));
        break;
      }
      case 23: {  // rlwnm
        const int sh = int(Gpr(ctx, rd) & 31u);
        const int mb = (inst >> 6) & 0x1Fu;
        const int me = (inst >> 1) & 0x1Fu;
        SetGpr(ctx, ra, RotlMask(Gpr(ctx, ra), sh, mb, me));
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
        SetGpr(ctx, ra, RotlMask(Gpr(ctx, rd), sh, mb, me));
        break;
      }
      case 11:  // cmpi
        SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), uint32_t(simm), true);
        break;
      case 10:  // cmpli
        SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), uimm, false);
        break;
      case 18: {  // b
        const int32_t li = int32_t(inst & 0x03FFFFFCu);
        const uint32_t disp = uint32_t(li << 6 >> 6);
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
        const int32_t bd = int32_t(inst & 0xFFFCu);
        const uint32_t disp = uint32_t(bd << 16 >> 16);
        if (take) {
          next = (inst & 2u) ? disp : pc + disp;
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
        if (op == 19 && xo == 16) {  // bclr
          const int bo = (inst >> 21) & 0x1Fu;
          const int bi = (inst >> 16) & 0x1Fu;
          const bool take = BranchTaken(ctx, bo, bi);
          if (take) {
            next = uint32_t(ctx.lr);
            if (next == return_pc) return;
          }
        } else if (op == 19 && xo == 528) {  // bcctr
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
            ctx.lr = saved_lr;
            if (!link) return;
            next = after;
            break;
          }
          if (TW2_LookupRecompiledFunc != nullptr && TW2_LookupRecompiledFunc(next) != nullptr) {
            const uint64_t saved_lr = ctx.lr;
            ctx.lr = link ? uint64_t(after) : uint64_t(return_pc);
            CallCompiled(ctx, base, next);
            ctx.lr = saved_lr;
            if (!link) return;
            next = after;
            break;
          }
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
        } else if (xo == 20) {  // lwarx
          // tw2de (2026-12-15): the interlocked pair a reference count or a lock uses. There is one guest thread on
          // this path, so the reservation is not modelled: the load returns the word and the store that pairs with it
          // always reports success, which is what the guest's retry loop expects to see.
          SetGpr(ctx, rd, Load32(base, Gpr(ctx, ra) + Gpr(ctx, rb)));
        } else if (xo == 150) {  // stwcx.
          Store32(base, Gpr(ctx, ra) + Gpr(ctx, rb), Gpr(ctx, rd));
          PPCCRRegister& cr0 = CrField(ctx, 0);
          cr0.lt = 0;
          cr0.gt = 0;
          cr0.eq = 1;
          cr0.so = ctx.xer.so;
        } else if (xo == 444) {  // or / mr
          SetGpr(ctx, ra, Gpr(ctx, rd) | Gpr(ctx, rb));
        } else if (xo == 28) {  // and
          SetGpr(ctx, ra, Gpr(ctx, rd) & Gpr(ctx, rb));
        } else if (xo == 316) {  // xor
          SetGpr(ctx, ra, Gpr(ctx, rd) ^ Gpr(ctx, rb));
        } else if (xo == 124) {  // nor
          SetGpr(ctx, ra, ~(Gpr(ctx, rd) | Gpr(ctx, rb)));
        } else if (xo == 266) {  // add
          SetGpr(ctx, rd, Gpr(ctx, ra) + Gpr(ctx, rb));
        } else if (xo == 40) {  // subf
          SetGpr(ctx, rd, Gpr(ctx, rb) - Gpr(ctx, ra));
        } else if (xo == 235) {  // mullw
          // tw2de (2026-12-19): this was keyed on 232, which is not an opcode. mullw's XO is 235, so the case never
          // matched, every walk that reached a mullw gave up, and the call was skipped with r3 = 0. The b343a6b run
          // gave up 6515 times at 0x833C0D90, the word 0x7D6741D6, which is mullw r11,r7,r8.
          SetGpr(ctx, rd, uint32_t(int32_t(Gpr(ctx, ra)) * int32_t(Gpr(ctx, rb))));
        } else if (xo == 24) {  // slw
          SetGpr(ctx, ra, Gpr(ctx, rd) << (Gpr(ctx, rb) & 31));
        } else if (xo == 536) {  // srw
          SetGpr(ctx, ra, Gpr(ctx, rd) >> (Gpr(ctx, rb) & 31));
        } else if (xo == 792) {  // sraw
          SetGpr(ctx, ra, uint32_t(int32_t(Gpr(ctx, rd)) >> (Gpr(ctx, rb) & 31)));
        } else if (xo == 824) {  // srawi
          // tw2de (2026-12-19): the next instruction on the same path that mullw stopped (0x833C0DD0,
          // srawi r6,r10,4). The shift count is the instruction's SH field, not a register.
          const uint32_t sh = (inst >> 11) & 0x1Fu;
          SetGpr(ctx, ra, uint32_t(int32_t(Gpr(ctx, rd)) >> sh));
        } else if (xo == 1014 || xo == 502) {  // dcbz / dcbzl
          // tw2de (2026-12-19): the Xenon's data cache line is 128 bytes and both forms zero one block; the bit that
          // separates dcbzl from dcbz shows up in this 10-bit field as the 512. The case at 0x833C2870 of the function
          // at 0x833C0D68 uses eight of them in a row to clear a buffer, which is why the whole call was skipped.
          const uint32_t ea = (ra ? Gpr(ctx, ra) : 0) + Gpr(ctx, rb);
          if (base != nullptr) {
            for (uint32_t i = 0; i < 128; ++i) base[ea + i] = 0;
          }
        } else if (xo == 26) {  // cntlzw
          uint32_t v = Gpr(ctx, rd);
          int n = 0;
          while (n < 32 && ((v >> (31 - n)) & 1u) == 0) ++n;
          SetGpr(ctx, ra, uint32_t(n));
        } else if (xo == 954) {  // extsb
          SetGpr(ctx, ra, uint32_t(int32_t(int8_t(Gpr(ctx, rd)))));
        } else if (xo == 922) {  // extsh
          SetGpr(ctx, ra, uint32_t(int32_t(int16_t(Gpr(ctx, rd)))));
        } else if (xo == 0) {  // cmp
          SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), Gpr(ctx, rb), true);
        } else if (xo == 32) {  // cmpl
          SetCompare(ctx, (inst >> 23) & 7, Gpr(ctx, ra), Gpr(ctx, rb), false);
        } else if (xo == 23) {  // lwzx
          SetGpr(ctx, rd, Load32(base, Gpr(ctx, ra) + Gpr(ctx, rb)));
        } else if (xo == 151) {  // stwx
          Store32(base, Gpr(ctx, ra) + Gpr(ctx, rb), Gpr(ctx, rd));
        } else if (xo == 87) {  // lbzx
          SetGpr(ctx, rd, base[Gpr(ctx, ra) + Gpr(ctx, rb)]);
        } else if (xo == 215) {  // stbx
          base[Gpr(ctx, ra) + Gpr(ctx, rb)] = uint8_t(Gpr(ctx, rd));
        } else if (xo == 279) {  // lhzx
          SetGpr(ctx, rd, Load16(base, Gpr(ctx, ra) + Gpr(ctx, rb)));
        } else if (xo == 407) {  // sthx
          Store16(base, Gpr(ctx, ra) + Gpr(ctx, rb), uint16_t(Gpr(ctx, rd)));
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
  ReportGiveUp(pc, 0, 2, base, target);
  ctx.r3.u64 = 0;
}

extern "C" const char* Tw2UncompiledCallLine() {
  static char line[260];
  const int reason = g_giveup_reason.load(std::memory_order_relaxed);
  const char* why = reason == 1 ? "not an instruction this interpreter runs"
                    : reason == 2 ? "hit the 64 step limit"
                    : reason == 3 ? "pc left the code window"
                                  : "none yet";
  std::snprintf(line, sizeof(line),
                "uncompiled calls run by the interpreter: %llu, given up: %llu | last give-up at 0x%08X, instruction "
                "0x%08X, %s",
                g_interpreted.load(std::memory_order_relaxed), g_gave_up.load(std::memory_order_relaxed),
                g_giveup_pc.load(std::memory_order_relaxed), g_giveup_inst.load(std::memory_order_relaxed), why);
  return line;
}
