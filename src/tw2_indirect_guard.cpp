// tw2de (2026-12-09): report, and survive, a call to an address that is not a compiled function.
//
// v70 died 2 s in with "[FATAL] Call to invalid or unregistered function at guest address 0x48F20C4D".
// That address is outside the compiled code range (0x82340000-0x833C4CEC), outside the image
// (0x82000000-0x83950000) and outside guest RAM entirely, and it is odd, so it cannot be a function of
// this title: it is a data value that got called. The generated code sets ctx.lr to the return address
// into its caller right before an indirect call, so at the moment of the miss lr names the call site and
// r3 is the object the virtual call was made on.
//
// The runtime's own answer is InvalidFunctionTrap, which aborts the process and prints only the target.
// Here the miss is logged with the call site, the argument registers and the object's first words, and
// the call is skipped (r3 = 0) so the title keeps running. Every target is skipped from here on, including
// after 64 distinct ones: the runtime's trap takes the dispatcher mutex, and the guest has already been
// parked on that mutex for a whole run once.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>

#include <sys/syscall.h>
#include <unistd.h>

#include <android/log.h>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2Indirect"

// tw2de (2026-12-11, v97): the guest's own vtable dispatch reaches thunks the codegen never emitted, and answering those
// with a stub that returns 0 is how a virtual method the game needs quietly does nothing. These two run the real
// instructions instead, and give up the same way the stub did when they meet something they will not run blind.
extern "C" void* TW2_FunctionDispatcher();  // src/rex_boot.cpp
extern "C" bool TW2_FlagFilePresent(const char* name);  // src/tw2_graphics_selftest.cpp
extern "C" void Tw2SetUncompiledTarget(uint32_t target);
extern "C" void Tw2InterpretUncompiledCall(PPCContext& ctx, uint8_t* base);
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

// Beyond this many distinct unregistered targets the run has stopped being informative.
constexpr size_t kMaxDistinctTargets = 64;

// tw2de (2026-12-11, v96): the dispatcher lock is a recursive mutex, so the thread parked inside GetFunction is waiting
// on a different thread, and the main thread's stack can never name that thread. This reads the owner straight out of the
// mutex object instead of guessing from stacks. Offsets come from this SDK build's own code: ResolveIndirectFunction loads
// the dispatcher from Runtime+0xa0, and both it and GetFunction lock the recursive_mutex at dispatcher+0xa8. Bionic keeps
// the owning tid in the mutex's first word, so the answer is the tid itself, not an inference.
std::mutex g_miss_mutex;
std::set<uint32_t> g_miss_targets;
// tw2de (2026-12-19): the call sites of a null call. A null function pointer is answered E_FAIL on every occurrence,
// and the 05:11 run logged 32,937 identical lines that named no site at all - the first-miss line names one site and
// every repeat after it names none, so a second source of the same null call would have been invisible. This keeps
// the first eight distinct sites, and the line that repeats now carries the running count instead of the whole run.
std::set<uint32_t> g_null_sites;
uint64_t g_null_count = 0;
uint64_t g_miss_count = 0;
// Build 624: garbage-traversal throttle. In the 623 run a guest worker
// traversed a corrupted list, calling 0 and string/code-word "vtable"
// targets thousands of times and touching pages across the guest arena
// (RSS +2.8 GB) while presents stopped. Registered calls never reach this
// resolver and legit uncompiled thunks are inside the image, so only
// target 0 / outside-image targets count here. Past a high threshold
// (already pathological; legit runs saw single digits) each such call is
// slowed, capping the page-touch rate and giving the other guest threads
// CPU, and the explosion is named in the log with its call site instead
// of being collapsed away. The answer returned is unchanged (E_FAIL /
// skip), so no legit call's semantics change. Escape:
// tw2-no-garbage-throttle.txt.
uint64_t g_garbage_count = 0;
constexpr uint64_t kGarbageThrottleAfter = 512;
// tw2de (2026-12-10, v85): the newest miss, kept even when the target has been seen before, so the heartbeat can say
// whether the guest is still asking for something with nothing behind it long after the first log line was written.
std::atomic<uint32_t> g_last_target{0};
std::atomic<uint32_t> g_last_site{0};

// tw2de (2026-12-11, v89): which thread is inside the miss resolver right now, and how many have gone in. The v88 log
// settles where the main guest thread is: blocked on the dispatcher's recursive mutex inside this function. A
// recursive mutex blocks only when ANOTHER thread holds it, so "who holds it" is the whole bug now.
std::atomic<int> g_resolver_owner{0};
std::atomic<unsigned long long> g_resolver_entered{0};

// A skipped call: no work, and 0 where a result would be. Since v97 the resolver hands an uncompiled target to the
// interpreter instead, which falls back to exactly this answer when it meets an instruction it will not run blind.
// tw2de (2026-12-15): a call to address 0 has no implementation anywhere, and answering it with 0 is a lie the guest
// cannot see: every call site on this path tests the result with `blt` and walks on as if the work had been done, which
// is how the guest ends up spinning on a completion that was never submitted. src/tw2_import_overrides.cpp already
// states the rule for imports ("an import the port cannot honour must fail, not lie"); this is the same rule for a
// null function pointer. E_FAIL is what the guest's own error handling expects from a failed D3D call.
[[maybe_unused]] void Tw2NullTargetFails(PPCContext& ctx, uint8_t* base) {
    (void)base;
    ctx.r3.u64 = 0x80004005u;  // E_FAIL
}

[[maybe_unused]] void Tw2SkipCall(PPCContext& ctx, uint8_t* base) {
    (void)base;
    ctx.r3.u64 = 0;
}

uint32_t GuestWord(uint8_t* base, uint32_t addr) {
    if (!base || addr < 0x1000u) return 0xFFFFFFFFu;
    const uint8_t* p = base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

}  // namespace

// tw2de (2026-12-11, v89): the two addresses this port registers natively, answered without the dispatcher. Asking the
// dispatcher for them takes the recursive mutex that the v88 log shows the main thread stuck on; this path never
// touches it, so a lock held by another thread cannot block the guest on the one resolution we already understand.
extern "C" ::PPCFunc* TW2_MissingFunctionFor(uint32_t address) __attribute__((weak));

// tw2de (2026-12-11, v93): the dispatcher's own function table, read without its lock.
//
// The runtime builds one table at image_base + image_size (0x82000000 + 0x1950000 = 0x83950000 in the guest arena), one
// 8-byte function pointer per 4 bytes of code in 0x82340000..0x833C4CEC, and the generated code reads it inline with no
// lock. That is the same lookup GetFunction performs, so the answer is identical; what differs is the mutex. The v91 log
// has the guest main thread parked inside this resolver waiting for that mutex, so this reads the table directly
// instead. A boot-time self-check compares four lookups against GetFunction before this path is used at all; if any of
// them disagrees, the resolver falls back to the locked call and nothing changes.
std::atomic<int> g_lockfree_ok{0};

// tw2de (2026-12-15): the guest's dispatch table for the device state setter, and how big the device block is
// (kBlockSize in renut_engine/gpu/d3d/hooks/device.cpp: the D3D block plus the side buffer plus the fence, well
// under 0x40000). Reads outside the block are refused so the probe can never fault the boot.
constexpr uint32_t kDispatchSite = 0x82475768u;
constexpr uint32_t kDispatchTable = 0x8355B47Cu;
constexpr uint32_t kDeviceSpan = 0x40000u;

constexpr uint32_t kTableBase = 0x83950000u;
constexpr uint32_t kCodeBase = 0x82340000u;
constexpr uint32_t kCodeEnd = 0x833C4CECu;

::PPCFunc* TableLookup(uint8_t* base, uint32_t address) {
    if (base == nullptr || address < kCodeBase || address >= kCodeEnd) {
        return nullptr;
    }
    const uint32_t index = (address - kCodeBase) >> 2;
    const auto* table = reinterpret_cast<const uint64_t*>(base + kTableBase);
    return reinterpret_cast<::PPCFunc*>(table[index]);
}

// The tid inside the miss resolver right now, or 0. The heartbeat takes this thread's host stack, which is the one
// thing that names whoever is holding the dispatcher lock.
extern "C" int TW2_ResolverOwnerTid() { return g_resolver_owner.load(); }

// For the heartbeat: whether a thread is sitting inside the miss resolver, and which one.
extern "C" const char* TW2_ResolverOwnerReport() {
    static char buf[200];
    const int owner = g_resolver_owner.load();
    if (owner == 0) {
        std::snprintf(buf, sizeof(buf), "nobody is inside the miss resolver (%llu entered so far)",
                      g_resolver_entered.load());
        return buf;
    }
    char comm[32] = {0};
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", owner);
    if (FILE* f = std::fopen(path, "r")) {
        if (std::fgets(comm, sizeof(comm), f) == nullptr) {
            comm[0] = 0;
        }
        std::fclose(f);
        for (char* c = comm; *c != 0; ++c) {
            if (*c == '\n') *c = 0;
        }
    }
    std::snprintf(buf, sizeof(buf), "tid %d '%s' is inside the miss resolver and has not come out (%llu entered)",
                  owner, comm, g_resolver_entered.load());
    return buf;
}

// tw2de: for the HUD, so a screenshot says whether the guard has fired.
extern "C" uint64_t TW2_IndirectMissCount() {
    std::lock_guard<std::mutex> lock(g_miss_mutex);
    return g_miss_count;
}

extern "C" uint32_t TW2_IndirectLastTarget() { return g_last_target.load(); }

extern "C" uint32_t TW2_IndirectLastSite() { return g_last_site.load(); }

// tw2de (2026-12-11, v93): asked once at boot, after the module is launched and the tables are populated. Every address
// here is one the logs have already seen: the two this port registers, the module entry point, and a guest thread entry.
// tw2de (2026-12-11, v94): this must not call the dispatcher. The v93 version compared the table against GetFunction,
// and in the 18:31 run that call blocked on the very mutex the build was written to avoid: the boot thread never
// printed this line, never started the sampler and never reached the heartbeat, and the guest parked on the same lock a
// few calls later. The comparison is against pointers this port owns, which needs no lock at all: if the table holds
// our two registered functions at the two indices the guest's vtables point at, the layout is right.
extern "C" int TW2_VerifyLockFreeTable(uint8_t* base) {
    if (base == nullptr) {
        return 0;
    }
    int agree = 0;
    const uint32_t registered[] = {0x82F71680u, 0x82472828u};
    for (uint32_t address : registered) {
        ::PPCFunc* expected = TW2_MissingFunctionFor != nullptr ? TW2_MissingFunctionFor(address) : nullptr;
        ::PPCFunc* from_table = TableLookup(base, address);
        if (expected != nullptr && from_table == expected) {
            ++agree;
        } else {
            LOGI("lock-free table: 0x%08X holds 0x%llX, expected 0x%llX", address,
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(from_table)),
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(expected)));
        }
    }
    const ::PPCFunc* generated = TableLookup(base, 0x82880808u);
    if (generated != nullptr) {
        ++agree;
    } else {
        LOGI("lock-free table: the module entry 0x82880808 is empty in the table");
    }
    const bool ok = agree == 3;
    g_lockfree_ok.store(ok ? 1 : 0);
    LOGI("lock-free table: %d of 3 probes agree, lock-free path %s", agree, ok ? "ON" : "OFF");
    return ok ? 1 : 0;
}

extern "C" int TW2_LockFreeTableOk() { return g_lockfree_ok.load(); }

namespace rex::runtime {

PPCFunc* Tw2ResolveIndirectMiss(uint32_t target, PPCContext& ctx, uint8_t* base) {
    // tw2de (2026-12-11, v89): say who is inside, and clear it on every way out.
    const int self = static_cast<int>(::syscall(SYS_gettid));
    g_resolver_owner.store(self);
    ++g_resolver_entered;
    struct OwnerClear {
        ~OwnerClear() { g_resolver_owner.store(0); }
    } owner_clear;
    if (TW2_MissingFunctionFor != nullptr) {
        if (::PPCFunc* known = TW2_MissingFunctionFor(target)) {
            return known;
        }
    }
    // tw2de (2026-12-11, v95): no dispatcher call, and no assumption about the table layout either. The generated code
    // only reaches this function when its own inline lookup of `target` found nothing, so GetFunction would answer
    // nothing too, and the only thing asking costs is the dispatcher's recursive mutex. The v94 run proves it: with the
    // table read refused by its own self-check, this fell back to GetFunction and the guest parked on that mutex for the
    // whole 260 seconds. The answer here is now purely local: what this port registered, or a skipped call.
    const uint32_t call_site = static_cast<uint32_t>(ctx.lr);
    const uint32_t object = static_cast<uint32_t>(ctx.r3.u64);
    g_last_target.store(target);
    g_last_site.store(call_site);

    bool first = false;
    size_t distinct = 0;
    {
        std::lock_guard<std::mutex> lock(g_miss_mutex);
        first = g_miss_targets.insert(target).second;
        distinct = g_miss_targets.size();
        ++g_miss_count;
    }

    if (first) {
        LOGI("indirect call to unregistered 0x%08X: call site lr=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X",
             target, call_site, object, static_cast<uint32_t>(ctx.r4.u64), static_cast<uint32_t>(ctx.r5.u64),
             static_cast<uint32_t>(ctx.r6.u64));
        // tw2de (2026-12-15): the caller's own registers and frame.
        //
        // The null call at 0x82D79064 reads `lwz r11,88(r30); lwz r3,180(r11)`, and there are two ways for that to end
        // at 0: the field at +88 is null, or the field at +180 of what +88 points to is. The line above cannot tell them
        // apart because r30 is not in it. It is now, with the caller's saved words, so one run answers which object is
        // missing instead of a second build being needed to ask.
        LOGI("  caller: r27=0x%08X r28=0x%08X r29=0x%08X r30=0x%08X r31=0x%08X r1=0x%08X",
             static_cast<uint32_t>(ctx.r27.u64), static_cast<uint32_t>(ctx.r28.u64), static_cast<uint32_t>(ctx.r29.u64),
             static_cast<uint32_t>(ctx.r30.u64), static_cast<uint32_t>(ctx.r31.u64), static_cast<uint32_t>(ctx.r1.u32));
        const uint32_t sp = static_cast<uint32_t>(ctx.r1.u32);
        // The guest's thread stacks live in 0x70000000-0x7F000000; anything outside that is not a frame, and reading it
        // from inside the resolver would be a fault in the one function that must not fault.
        if (base != nullptr && sp >= 0x70000000u && sp < 0x7F000000u) {
            LOGI("  frame %08X: %08X %08X %08X %08X %08X %08X %08X %08X | %08X %08X %08X %08X %08X %08X %08X %08X",
                 sp, GuestWord(base, sp + 0), GuestWord(base, sp + 4), GuestWord(base, sp + 8),
                 GuestWord(base, sp + 12), GuestWord(base, sp + 16), GuestWord(base, sp + 20),
                 GuestWord(base, sp + 24), GuestWord(base, sp + 28), GuestWord(base, sp + 32),
                 GuestWord(base, sp + 36), GuestWord(base, sp + 40), GuestWord(base, sp + 44),
                 GuestWord(base, sp + 48), GuestWord(base, sp + 52), GuestWord(base, sp + 56),
                 GuestWord(base, sp + 60));
        }
        if (base && object >= 0x1000u) {
            LOGI("  object 0x%08X: [0]=0x%08X [4]=0x%08X [8]=0x%08X [12]=0x%08X [16]=0x%08X", object,
                 GuestWord(base, object + 0), GuestWord(base, object + 4), GuestWord(base, object + 8),
                 GuestWord(base, object + 12), GuestWord(base, object + 16));
            const uint32_t vtable = GuestWord(base, object);
            if (vtable >= 0x1000u && vtable < 0xFFFFFFF0u) {
                LOGI("  vtable 0x%08X: [0]=0x%08X [4]=0x%08X [8]=0x%08X [12]=0x%08X [16]=0x%08X", vtable,
                     GuestWord(base, vtable + 0), GuestWord(base, vtable + 4), GuestWord(base, vtable + 8),
                     GuestWord(base, vtable + 12), GuestWord(base, vtable + 16));
            }
        }
        // tw2de (2026-12-15): the device dispatch that lands on 0.
        //
        // sub_824756F0 (lr 0x82475768) reads a function pointer out of the device and calls it:
        //     lwz  r3,0(r30)        ; the device, from the wrapper the caller passed
        //     lwzx r11,r10,r9       ; table[index], the guest's own table at 0x8355B47C
        //     add  r8,r11,r3        ; device + table[index]
        //     lwz  r7,64(r8)        ; the pointer it calls
        //     mtctr r7 ; bctrl
        // That word is 0 on this run, so the call goes nowhere and the caller's work never happens. Nothing in the
        // game's own device constructor (sub_82D1C8B8 / sub_82D1DC78 / sub_82D130C8) writes it, so the question is
        // which offset it sits at and what the path we replace (InitializeHardwareDevice, sub_826D59A0, which is not
        // in the recompiled tree) would have put there. Print the table and the word each entry selects.
        if (call_site == kDispatchSite && base != nullptr) {
            const uint32_t index = static_cast<uint32_t>(ctx.r5.u64);
            LOGI("  device dispatch at the site: device=0x%08X index=%u table=0x%08X", object, index, kDispatchTable);
            for (uint32_t i = 0; i < 8; ++i) {
                const uint32_t entry = GuestWord(base, kDispatchTable + i * 4);
                const uint32_t field = object + entry + 64u;
                if (entry < kDeviceSpan && field > object && field < object + kDeviceSpan) {
                    LOGI("  table[%u]=0x%08X: device+0x%X+64 = 0x%08X holds 0x%08X", i, entry, entry, field,
                         GuestWord(base, field));
                } else {
                    LOGI("  table[%u]=0x%08X: outside the device block", i, entry);
                }
            }
            LOGI("  device head: %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X | %08X %08X %08X %08X",
                 GuestWord(base, object + 0), GuestWord(base, object + 4), GuestWord(base, object + 8),
                 GuestWord(base, object + 12), GuestWord(base, object + 16), GuestWord(base, object + 20),
                 GuestWord(base, object + 24), GuestWord(base, object + 28), GuestWord(base, object + 32),
                 GuestWord(base, object + 36), GuestWord(base, object + 40), GuestWord(base, object + 44),
                 GuestWord(base, object + 48), GuestWord(base, object + 52), GuestWord(base, object + 56),
                 GuestWord(base, object + 60));
            LOGI("  device +64: %08X %08X %08X %08X", GuestWord(base, object + 64), GuestWord(base, object + 68),
                 GuestWord(base, object + 72), GuestWord(base, object + 76));
        }
        LOGI("  %zu distinct unregistered targets so far", distinct);
    }

    // tw2de (2026-12-11, v95): this used to hand the target to the runtime's own trap after 64 distinct misses, and that
    // trap takes the same dispatcher mutex. A garbage target must not be able to park the guest either, so the answer
    // stays local here too: skip the call, say so once, and keep the guest running.
    if (distinct > kMaxDistinctTargets && distinct == kMaxDistinctTargets + 1) {
        LOGI("indirect calls: more than %zu distinct unregistered targets; every one of them is skipped from here on",
             kMaxDistinctTargets);
    }
    // Build 624: count and, past the threshold, throttle garbage targets
    // (0, or outside the image 0x82000000-0x83950000: a string/code word
    // called as a vtable). In-image uncompiled targets keep the
    // interpreter path at full speed, exactly as before.
    const bool garbage = target == 0 || target < 0x82000000u || target >= 0x83950000u;
    if (garbage) {
        uint64_t garbage_count = 0;
        {
            std::lock_guard<std::mutex> lock(g_miss_mutex);
            garbage_count = ++g_garbage_count;
        }
        if (garbage_count == kGarbageThrottleAfter + 1 ||
            (garbage_count > kGarbageThrottleAfter && garbage_count % 1000 == 0)) {
            LOGI("[guest-garbage] %llu indirect calls to 0/garbage targets (latest target=0x%08X "
                 "lr=0x%08X r3=0x%08X): guest is traversing a corrupted list; throttling "
                 "these calls so it cannot starve the frame loop or touch the whole arena "
                 "(escape tw2-no-garbage-throttle.txt)",
                 static_cast<unsigned long long>(garbage_count), target, call_site, object);
        }
        static const bool no_throttle = TW2_FlagFilePresent("tw2-no-garbage-throttle.txt");
        if (!no_throttle && garbage_count > kGarbageThrottleAfter) {
            // ~2 ms per garbage call caps the traversal at ~500 calls/s on
            // this thread. Other guest threads keep running; if the list
            // is finite it still completes, just without the RSS blow-up.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    if (target == 0) {
        uint64_t null_count = 0;
        {
            std::lock_guard<std::mutex> lock(g_miss_mutex);
            null_count = ++g_null_count;
            if (g_null_sites.size() < 8 && g_null_sites.insert(call_site).second) {
                LOGI("indirect call to 0 from a new call site: lr=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X "
                     "(%zu sites so far)",
                     call_site, object, static_cast<uint32_t>(ctx.r4.u64), static_cast<uint32_t>(ctx.r5.u64),
                     static_cast<uint32_t>(ctx.r6.u64), g_null_sites.size());
            }
        }
        if (null_count <= 8 || null_count % 1000 == 0) {
            LOGI("indirect call to 0: answered E_FAIL, so the caller takes its own error path instead of waiting for "
                 "work that was never submitted (occurrence %llu)",
                 static_cast<unsigned long long>(null_count));
        }
        return &Tw2NullTargetFails;
    }
    Tw2SetUncompiledTarget(target);
    return &Tw2InterpretUncompiledCall;
}

}  // namespace rex::runtime

// tw2de (2026-12-11, v96): who owns the dispatcher lock, read from the mutex itself. Lock-free: one pointer load and two
// word loads, with the log module's recovery point around them so a wrong offset becomes a line instead of a dead app.
extern "C" const char* TW2_DispatcherLockOwnerLine() {
  static char out[320];
  out[0] = 0;
  Tw2Log::Recovery rec;
  if (sigsetjmp(rec.jb, 1) != 0) {
    std::snprintf(out, sizeof(out), "dispatcher lock owner: reading the mutex faulted (%s)", Tw2Log::LastFaultReport());
    return out;
  }
  Tw2Log::Arm(&rec);
  // tw2de (2026-12-16): the v96 note below was right about the symptom and wrong about the cure - the accessor is
  // inline, so calling it here reads this translation unit's rex::Runtime layout, not the runtime library's, and the
  // v95 log's "different offset" was exactly that. The dispatcher now comes from src/rex_boot.cpp, which is compiled
  // against the runtime's own SDK and is where the boot line's dispatcher address comes from.
  const uintptr_t dispatcher = reinterpret_cast<uintptr_t>(TW2_FunctionDispatcher());
  if (dispatcher == 0) {
    Tw2Log::Disarm();
    std::snprintf(out, sizeof(out), "dispatcher lock owner: the dispatcher is not built yet");
    return out;
  }
  const auto* words = reinterpret_cast<const volatile uint32_t*>(dispatcher + 0xa8);
  const uint32_t word0 = words[0];
  const uint32_t word1 = words[1];
  Tw2Log::Disarm();
  std::snprintf(out, sizeof(out),
                "dispatcher lock owner: dispatcher 0x%llx, mutex words 0x%08x 0x%08x (owner tid %u, recursion %u)",
                static_cast<unsigned long long>(dispatcher), word0, word1, word0, word1);
  return out;
}
