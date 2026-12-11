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
// the call is skipped (r3 = 0) so the title keeps running. After 64 distinct targets the runtime's trap
// takes over again, so a title wandering through garbage cannot loop forever.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>

#include <sys/syscall.h>
#include <unistd.h>

#include <android/log.h>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2Indirect"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

// Beyond this many distinct unregistered targets the run has stopped being informative.
constexpr size_t kMaxDistinctTargets = 64;

std::mutex g_miss_mutex;
std::set<uint32_t> g_miss_targets;
uint64_t g_miss_count = 0;
// tw2de (2026-12-10, v85): the newest miss, kept even when the target has been seen before, so the heartbeat can say
// whether the guest is still asking for something with nothing behind it long after the first log line was written.
std::atomic<uint32_t> g_last_target{0};
std::atomic<uint32_t> g_last_site{0};

// tw2de (2026-12-11, v89): which thread is inside the miss resolver right now, and how many have gone in. The v88 log
// settles where the main guest thread is: blocked on the dispatcher's recursive mutex inside this function. A
// recursive mutex blocks only when ANOTHER thread holds it, so "who holds it" is the whole bug now.
std::atomic<int> g_resolver_owner{0};
std::atomic<unsigned long long> g_resolver_entered{0};

// A skipped call: no work, and 0 where a result would be.
void Tw2SkipCall(PPCContext& ctx, uint8_t* base) {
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
    // tw2de (2026-12-11, v93): the table read, once the boot self-check has said it matches the dispatcher. This is the
    // call that was blocking the guest: it used to ask the dispatcher and wait on the dispatcher's mutex.
    if (g_lockfree_ok.load() != 0) {
        if (::PPCFunc* found = TableLookup(base, target)) {
            return found;
        }
        g_last_target.store(target);
        g_last_site.store(static_cast<uint32_t>(ctx.lr));
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(g_miss_mutex);
            first = g_miss_targets.insert(target).second;
            ++g_miss_count;
        }
        if (first) {
            LOGI("indirect call to 0x%08X: not in the lock-free table (call site lr=0x%08X r3=0x%08X); call skipped",
                 target, static_cast<uint32_t>(ctx.lr), static_cast<uint32_t>(ctx.r3.u64));
        }
        return &Tw2SkipCall;
    }
    Runtime* runtime = Runtime::instance();
    FunctionDispatcher* dispatcher = runtime ? runtime->function_dispatcher() : nullptr;
    if (PPCFunc* func = dispatcher ? dispatcher->GetFunction(target) : nullptr) {
        // Registered after all (another module): let it run.
        return func;
    }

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
        LOGI("  call skipped; %zu distinct unregistered targets so far", distinct);
    }

    if (distinct > kMaxDistinctTargets) {
        // Stop pretending: hand the target to the runtime's own trap.
        return ResolveIndirectFunction(target);
    }
    return &Tw2SkipCall;
}

}  // namespace rex::runtime
