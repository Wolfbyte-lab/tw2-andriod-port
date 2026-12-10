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
#include <mutex>
#include <set>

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

// tw2de: for the HUD, so a screenshot says whether the guard has fired.
extern "C" uint64_t TW2_IndirectMissCount() {
    std::lock_guard<std::mutex> lock(g_miss_mutex);
    return g_miss_count;
}

extern "C" uint32_t TW2_IndirectLastTarget() { return g_last_target.load(); }

extern "C" uint32_t TW2_IndirectLastSite() { return g_last_site.load(); }

namespace rex::runtime {

PPCFunc* Tw2ResolveIndirectMiss(uint32_t target, PPCContext& ctx, uint8_t* base) {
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
