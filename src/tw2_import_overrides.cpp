// tw2de (2026-12-09): kernel imports that the linked SDK archive stubs out, implemented here instead.
//
// The shipped build does not run src/tw2_hle_runtime.cpp's kernel stand-in. The generated code calls the
// SDK's own __imp__* functions through the guest function table in generated_src/tw2_android_init.cpp, and
// the archive the APK links (renut_thirdparty/lib/librexruntime.a) answers 44 of the game's 230 kernel
// imports with a stub: 17 return 0, 16 return a fixed constant, 4 have empty bodies, 4 log and return, and
// 3 have one stubbed branch. tools/patches/tw2_import_overrides.py repoints the table entries of the ones
// implemented here at the functions below, so the fix lives in this repo instead of in a rebuilt archive.
//
// The ABI is the SDK's own: void(PPCContext&, uint8_t*), guest memory at base + guest address, arguments in
// r3..r10, result in r3. A function here must leave r3 with what the guest expects, because the stub it
// replaces did.

#include <dlfcn.h>  // tw2de (2026-12-16): the trap site as an offset into the loaded library
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "tw2_real_fix.h"  // F37: async IO completion + yield pacing decisions

#include <android/log.h>

#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>  // tw2de (2026-12-15): the thread registry, for the guest-thread caller frame
#include <rex/system/xthread.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2Imp"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

// The guest keeps strings in its own address space at base + address; the image starts well above zero,
// so anything below 4 KiB is a null or garbage pointer rather than a string.
const char* GuestString(uint8_t* base, uint32_t addr) {
    if (!base || addr < 0x1000u) return nullptr;
    return reinterpret_cast<const char*>(base + addr);
}

}  // namespace

// tw2de (2026-12-16): the guest thread's host stack, for the fourth trap on a thread, and every other guest thread's,
// because a fault on one thread is often another thread's lock.
extern "C" const char* TW2_GuestNativeBacktrace();
extern "C" int TW2_OtherGuestThreadTid(int index);
extern "C" const char* TW2_GuestNativeBacktraceForTid(int tid);

// tw2de (2026-12-16): called from the generated ppc_trap for a tw/td trap, through tools/patches/tw2_trap_report.py.
//
// The generated handler prints the type and nothing else, so a trap on the render thread - which is where the 03:07 run
// stops, the first time the guest is about to draw - reads as four identical lines. This prints what the guest was
// holding when it trapped: the link register, the argument registers, and the first 64 characters of every argument
// register that points at something readable. A guest assert leaves its expression, file and message in r3, r4 and r6,
// so the text is usually in one of them.
// tw2de (2026-12-16): the 04:43 run dies within milliseconds of four of these on one thread and leaves nothing: no
// crash block, no module map, no backtrace, and one trap line cut in half. Three things follow.
//
// First, this line goes out with write(2) before anything else runs, so it cannot be lost to a stdio buffer or a lock.
// Second, it says where the trap came from in a way that can be resolved afterwards: the host return address of this
// call site as an offset into the library, which llvm-nm turns into the generated function's own name - that name is
// the guest address of the function that trapped. Third, it prints the guest words around lr, decoded far enough to
// tell a tw from a td and to show the instructions after it, because a conditional tw (TO != 31) that fires is a
// different bug from an unconditional one the compiler emitted for a default case.
namespace {

// The host call site, as an offset into the loaded library, so a later nm on the artifact names the function. The
// address is passed in: __builtin_return_address(0) read inside this helper would name this helper's caller, which is
// Tw2ReportTrap itself and not the generated code that trapped.
unsigned long long HostSiteOffset(const void* ra, const char*& module_out) {
    module_out = "?";
    Dl_info info{};
    if (::dladdr(ra, &info) == 0 || info.dli_fbase == nullptr) {
        return 0;
    }
    module_out = info.dli_fname != nullptr ? info.dli_fname : "?";
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ra) -
                                           reinterpret_cast<uintptr_t>(info.dli_fbase));
}

// "tw 31,0,0" / "td 5,0,0" for a word that is one, nothing for a word that is not.
const char* DecodeTrapWord(uint32_t word, char* out, size_t cap) {
    if ((word >> 26) != 31u) {
        return nullptr;
    }
    const uint32_t xo = (word >> 1) & 0x3FFu;
    if (xo != 4u && xo != 68u) {
        return nullptr;
    }
    const unsigned to = (word >> 21) & 0x1Fu;
    const unsigned ra = (word >> 16) & 0x1Fu;
    const unsigned rb = (word >> 11) & 0x1Fu;
    std::snprintf(out, cap, "%s %u,%u,%u", xo == 4u ? "tw" : "td", to, ra, rb);
    return out;
}

// The guest words around the trap's return address: the trapping instruction is in this window whenever the trap sits
// in the same function that was entered through a call, which is the shape of every one of these so far.
void AppendGuestWindow(char* out, size_t cap, size_t& len, uint8_t* base, uint32_t around) {
    const int before = 20;
    const int after = 6;
    for (int i = -before; i <= after; ++i) {
        const uint32_t addr = around + static_cast<uint32_t>(i * 4);
        uint32_t word = 0;
        std::memcpy(&word, base + addr, sizeof(word));
        word = __builtin_bswap32(word);
        char decoded[32];
        const char* mnemonic = DecodeTrapWord(word, decoded, sizeof(decoded));
        const int written = std::snprintf(out + len, cap - len, "%s%08X:%08X%s%s", (len == 0 ? "" : " "), addr, word,
                                          mnemonic != nullptr ? "=" : "", mnemonic != nullptr ? mnemonic : "");
        if (written <= 0 || static_cast<size_t>(written) >= cap - len) {
            return;
        }
        len += static_cast<size_t>(written);
    }
}

}  // namespace

// tw2de (2026-12-16): the site is ppc_trap's own caller, passed in by the patch: read inside this function it would
// name ppc_trap (which is what it did, a constant offset into this library on every trap), not the generated
// function that trapped.
extern "C" __attribute__((noinline)) void Tw2ReportTrap(PPCContext& ctx, uint8_t* base, unsigned short trap_type,
                                                       const void* site_address) {
    static std::atomic<int> reported{0};
    thread_local int thread_traps = 0;
    ++thread_traps;
    const int total = reported.fetch_add(1) + 1;
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);
    const char* module = "?";
    const unsigned long long site = HostSiteOffset(site_address != nullptr ? site_address : __builtin_return_address(0),
                                                  module);

    // Before anything else, with write(2): if this is the call the process does not come back from, this line is the
    // whole record.
    char head[256];
    std::snprintf(head, sizeof(head), "[trap] type %u thread#%d total#%d lr %08X site %s+0x%llX r1 %08X r3 %08X r4 %08X r10 %08X r11 %08X\n",
                  trap_type, thread_traps, total, lr, module, site, static_cast<uint32_t>(ctx.r1.u32),
                  static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r4.u64),
                  static_cast<uint32_t>(ctx.r10.u64), static_cast<uint32_t>(ctx.r11.u64));
    Tw2Log::RawNote(head);

    // What the guest's own code looks like at the trap, and whether it is a conditional trap that should not have fired.
    // Read from guest memory only when the link register is inside the image: this diagnostic must not be the thing that
    // faults, and a trap taken with a bogus lr would otherwise read below the mapping.
    if (lr >= 0x82000000u && lr < 0x84000000u) {
        char window[1400];
        size_t len = 0;
        window[0] = '\0';
        AppendGuestWindow(window, sizeof(window), len, base, lr);
        if (len > 0) {
            char line[1500];
            std::snprintf(line, sizeof(line), "[trap] guest words around lr: %s\n", window);
            Tw2Log::RawNote(line);
        }
    }

    // tw2de (2026-12-16): the object the trap was working on. Every trap in the 14:30 and 14:38 runs sits in the game's
    // own surface maths (sub_82D2C080), where the divisor is a surface dimension that came out zero, and the registers
    // alone do not say which object that dimension belongs to. The first eight words of whatever r3 and r4 point at do:
    // a surface header carries its width and height there. Only heap addresses are read, so this cannot fault on a
    // register holding a constant.
    if (total <= 8) {
        for (int reg = 3; reg <= 4; ++reg) {
            const uint32_t address = static_cast<uint32_t>((reg == 3) ? ctx.r3.u64 : ctx.r4.u64);
            if (address < 0x40000000u || address >= 0x50000000u) {
                continue;
            }
            char words[220];
            size_t used = 0;
            words[0] = '\0';
            for (int i = 0; i < 8; ++i) {
                uint32_t word = 0;
                std::memcpy(&word, base + address + i * 4, sizeof(word));
                const int written = std::snprintf(words + used, sizeof(words) - used, "%s%08X", i ? " " : "",
                                                  __builtin_bswap32(word));
                if (written <= 0 || static_cast<size_t>(written) >= sizeof(words) - used) {
                    break;
                }
                used += static_cast<size_t>(written);
            }
            char line[320];
            std::snprintf(line, sizeof(line), "[trap] r%d object at %08X: %s\n", reg, address, words);
            Tw2Log::RawNote(line);
        }
    }

    // Four on one thread is where the 04:43 run died: say the rest of it, once, on the way through.
    if (thread_traps == 4) {
        char detail[512];
        std::snprintf(detail, sizeof(detail),
                      "[trap] four traps on this thread; guest lr %08X ctr %08X r5 %08X r6 %08X r7 %08X r8 %08X\n", lr,
                      static_cast<uint32_t>(ctx.ctr.u64), static_cast<uint32_t>(ctx.r5.u64),
                      static_cast<uint32_t>(ctx.r6.u64), static_cast<uint32_t>(ctx.r7.u64),
                      static_cast<uint32_t>(ctx.r8.u64));
        Tw2Log::RawNote(detail);
        const char* guest = TW2_GuestNativeBacktrace();
        if (guest != nullptr) {
            char stack[1200];
            std::snprintf(stack, sizeof(stack), "[trap] host stack at the fourth trap: %s\n", guest);
            Tw2Log::RawNote(stack);
        }
        for (int i = 0; i < 8; ++i) {
            const int tid = TW2_OtherGuestThreadTid(i);
            if (tid < 0) {
                break;
            }
            char other[900];
            std::snprintf(other, sizeof(other), "[trap] thread %d at the fourth trap: %s\n", tid,
                          TW2_GuestNativeBacktraceForTid(tid));
            Tw2Log::RawNote(other);
        }
    }

    if (total > 8) return;
    const auto r = [&](int i) { return static_cast<uint32_t>((i == 3) ? ctx.r3.u64 : (i == 4) ? ctx.r4.u64
                                                         : (i == 5) ? ctx.r5.u64 : (i == 6) ? ctx.r6.u64
                                                         : (i == 7) ? ctx.r7.u64 : ctx.r8.u64); };
    // tw2de (2026-12-16): r9-r15 as well. sub_82D2C080 divides by the format block dimensions it keeps in r10/r11 at
    // its divide sites (0x82D2C6E4/0x6E8, 0x82D2C360/0x364, 0x82D2C580/0x588), and the r3-r8 line could not say
    // which of the two slots held the zero. With r10 and r11 in the line, one run names it.
    const auto g = [&](int i) -> uint32_t {
        switch (i) {
        case 3: return static_cast<uint32_t>(ctx.r3.u64);
        case 4: return static_cast<uint32_t>(ctx.r4.u64);
        case 5: return static_cast<uint32_t>(ctx.r5.u64);
        case 6: return static_cast<uint32_t>(ctx.r6.u64);
        case 7: return static_cast<uint32_t>(ctx.r7.u64);
        case 8: return static_cast<uint32_t>(ctx.r8.u64);
        case 9: return static_cast<uint32_t>(ctx.r9.u64);
        case 10: return static_cast<uint32_t>(ctx.r10.u64);
        case 11: return static_cast<uint32_t>(ctx.r11.u64);
        case 12: return static_cast<uint32_t>(ctx.r12.u64);
        case 13: return static_cast<uint32_t>(ctx.r13.u64);
        case 14: return static_cast<uint32_t>(ctx.r14.u64);
        case 15: return static_cast<uint32_t>(ctx.r15.u64);
        default: return 0;
        }
    };
    LOGI("[trap] type %u lr 0x%08X r1 0x%08X r3 0x%08X r4 0x%08X r5 0x%08X r6 0x%08X r7 0x%08X r8 0x%08X "
         "r9 0x%08X r10 0x%08X r11 0x%08X r12 0x%08X r13 0x%08X r14 0x%08X r15 0x%08X",
         trap_type, static_cast<uint32_t>(ctx.lr), static_cast<uint32_t>(ctx.r1.u32), g(3), g(4), g(5), g(6), g(7),
         g(8), g(9), g(10), g(11), g(12), g(13), g(14), g(15));
    for (int i = 3; i <= 8; ++i) {
        const char* text = GuestString(base, r(i));
        if (text == nullptr) continue;
        // Only printable ASCII, so a register holding a number or a heap address does not spray binary into the log.
        char buf[68];
        size_t n = 0;
        while (n + 1 < sizeof(buf) && text[n] != '\0') {
            const unsigned char c = static_cast<unsigned char>(text[n]);
            if (c < 0x20 || c > 0x7E) break;
            buf[n] = static_cast<char>(c);
            ++n;
        }
        buf[n] = '\0';
        if (n >= 4) LOGI("[trap]   r%d -> \"%s\"", i, buf);
    }
}

// xboxkrnl RtlAssert(PVOID FailedAssertion, PVOID FileName, ULONG LineNumber, PSTR Message). The SDK answers this
// with REX_EXPORT_STUB, an empty body, so a failed assert in the guest is silent: the CRT prints nothing and the trap
// that follows is all the log shows. This prints what the assert said and then does exactly what the stub did - nothing -
// so the guest behaves as it does today and the reason for the trap is in the log.
//
// tw2de (2026-12-16): the 03:07 run ends this way on the render thread, the first time the guest is about to draw.
extern "C" void Tw2OvrRtlAssert(PPCContext& ctx, uint8_t* base) {
    const char* failed = GuestString(base, static_cast<uint32_t>(ctx.r3.u64));
    const char* file = GuestString(base, static_cast<uint32_t>(ctx.r4.u64));
    const uint32_t line = static_cast<uint32_t>(ctx.r5.u64);
    const char* message = GuestString(base, static_cast<uint32_t>(ctx.r6.u64));
    LOGI("[guest assert] %s failed (%s line %u): %s", failed ? failed : "(no expression)", file ? file : "(no file)",
         line, message ? message : "(no message)");
}

// xboxkrnl 0x0003 DbgPrint(const char* format, ...). The SDK stub logs only the call. The format is not
// interpreted (that needs the guest's varargs and the Xbox printf dialect); the literal text the title
// passes is logged, bounded, which is what a debug print is for.
extern "C" void Tw2OvrDbgPrint(PPCContext& ctx, uint8_t* base) {
    const char* text = GuestString(base, static_cast<uint32_t>(ctx.r3.u64));
    if (!text) return;
    char buf[256];
    size_t n = 0;
    while (n + 1 < sizeof(buf) && text[n] != '\0') {
        buf[n] = text[n];
        ++n;
    }
    buf[n] = '\0';
    if (n > 0) LOGI("[guest DbgPrint] %s", buf);
}

// xboxkrnl 0x0149 RtlUpcaseUnicodeChar(WCHAR ch) -> WCHAR. The SDK stub returns 0, which turns every
// upcased character the title compares or hashes into a null: a real uppercase mapping is the fix.
// Simple (one code unit to one code unit) mapping only, which is what this API is: Latin-1 and the micro
// sign; anything else is returned unchanged, as the console does for characters it has no mapping for.
extern "C" void Tw2OvrRtlUpcaseUnicodeChar(PPCContext& ctx, uint8_t* base) {
    (void)base;
    uint32_t ch = static_cast<uint32_t>(ctx.r3.u64) & 0xFFFFu;
    if (ch >= 'a' && ch <= 'z') {
        ch -= 0x20u;
    } else if (ch >= 0x00E0u && ch <= 0x00FEu && ch != 0x00F7u) {
        ch -= 0x20u;
    } else if (ch == 0x00B5u) {
        ch = 0x039Cu;  // micro sign -> Greek capital mu
    } else if (ch >= 0x0100u && ch <= 0x017Fu && (ch & 1u) == 0u) {
        ch -= 1u;  // Latin Extended-A: even code points are the uppercase forms
    }
    ctx.r3.u64 = ch;
}

// ---------------------------------------------------------------------------
// tw2de (2026-12-10): the guest's waits, with names and durations.
//
// The 03:33 run on the phone stopped dead after its config probes: the guest main thread was still alive at 90
// seconds with nothing else logged. A log cannot tell a slow load from a thread parked on a kernel object, because a
// wait prints nothing and a successful file open prints nothing either. These wrappers sit in front of the wait,
// event, semaphore, timer, task and audio imports, time the call, record which handle it was handed, and then call
// the SDK's own function: behaviour is unchanged, and the next log names the object the guest is parked on.
//
// Logging is bounded: the first kFirstCalls calls of each import, the first wait on each handle, any call that took
// longer than kSlowMs, and every kEvery-th call after that. The HUD reads the last wait from here, so a screenshot
// says where the guest stopped without a log file.

namespace {

constexpr int kFirstCalls = 20;
constexpr int kEvery = 100;
constexpr int kSlowMs = 250;
constexpr int kMaxHandles = 64;

struct HandleKind {
    uint32_t handle;
    const char* kind;
};
HandleKind g_handles[kMaxHandles];
std::atomic<int> g_handle_count{0};

// Guest memory is big-endian; a handle the guest reads back through a pointer has to be swapped.
uint32_t ReadGuestU32(const uint8_t* base, uint32_t guest_addr) {
    const uint32_t raw = *reinterpret_cast<const uint32_t*>(base + guest_addr);
    return __builtin_bswap32(raw);
}

// Defined with the F37 IO pass below; the F45 XAM pass stamps/repairs
// overlapped result words through it.
void WriteGuestU32(uint8_t* base, uint32_t guest_addr, uint32_t value);

// F45: deferred XAM completion watch, defined with the XAM pass below.
// Called (throttled inside) from wait/yield/XAM entry so a pending
// overlapped block is re-read after the issuing call returns -- the
// transition the old trace never observed.
void Tw2XamCheckPending();

void RememberHandle(uint32_t h, const char* kind) {
    if (h == 0) return;
    const int n = g_handle_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n && i < kMaxHandles; ++i) {
        if (g_handles[i].handle == h) return;
    }
    const int slot = g_handle_count.fetch_add(1, std::memory_order_relaxed);
    if (slot < kMaxHandles) {
        g_handles[slot].handle = h;
        g_handles[slot].kind = kind;
    }
}

const char* KindOf(uint32_t h) {
    const int n = g_handle_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n && i < kMaxHandles; ++i) {
        if (g_handles[i].handle == h) return g_handles[i].kind;
    }
    return "unknown";
}

// Read by the HUD and by the boot heartbeat.
std::atomic<const char*> g_last_wait{nullptr};
std::atomic<unsigned long long> g_last_wait_count{0};
std::atomic<unsigned int> g_last_wait_handle{0};
std::atomic<long long> g_last_wait_ms{0};
std::atomic<const char*> g_longest_wait{nullptr};
std::atomic<long long> g_longest_wait_ms{0};

// F39: entry note. A wait that parks forever never reaches the exit
// note, so before F39 the parked object was the one wait the log and
// the alive sampler could not name (last-wait named the previous,
// completed wait). Entry sets last-wait (ms -1 = in progress) and logs
// capped: first calls, first wait on a handle, and alertable waits --
// an alertable park is exactly the APC-completion shape, and the
// alertable flag/timeout were not captured at all before.
void NoteWaitEntry(const char* name, uint32_t handle, unsigned long long n, bool first_on_handle,
                   bool alertable, bool alertable_say, const uint32_t args[8]) {
    g_last_wait.store(name, std::memory_order_relaxed);
    g_last_wait_count.store(n, std::memory_order_relaxed);
    g_last_wait_handle.store(handle, std::memory_order_relaxed);
    g_last_wait_ms.store(-1, std::memory_order_relaxed);
    if (!(n <= kFirstCalls || first_on_handle || alertable_say)) return;
    LOGI("[wait] %s(0x%08X, %s) call %llu ENTER alertable %d r4 %08X r5 %08X r6 %08X r7 %08X r8 %08X r9 %08X",
         name, handle, KindOf(handle), n, alertable ? 1 : 0, args[1], args[2], args[3], args[4], args[5],
         args[6]);
}

void NoteWait(const char* name, uint32_t handle, unsigned long long n, long long ms, bool first_on_handle,
              bool alertable, uint32_t result) {
    g_last_wait.store(name, std::memory_order_relaxed);
    g_last_wait_count.store(n, std::memory_order_relaxed);
    g_last_wait_handle.store(handle, std::memory_order_relaxed);
    g_last_wait_ms.store(ms, std::memory_order_relaxed);
    if (ms > g_longest_wait_ms.load(std::memory_order_relaxed)) {
        g_longest_wait_ms.store(ms, std::memory_order_relaxed);
        g_longest_wait.store(name, std::memory_order_relaxed);
    }
    const bool say = n <= kFirstCalls || first_on_handle || ms >= kSlowMs || (n % kEvery) == 0;
    if (!say) return;
    // Result distinguishes signalled (0 / wait index) from timeout
    // (0x102) and STATUS_USER_APC (0xC0): an alertable wait returning
    // 0xC0 is APC delivery working; never returning is the stall.
    LOGI("[wait] %s(0x%08X, %s) call %llu took %lld ms alertable %d result 0x%08X", name, handle,
         KindOf(handle), n, ms, alertable ? 1 : 0, result);
}

// tw2de (2026-12-27, rev 7): the invisible wait. Everything above prints on return, so the one wait that matters --
// the one that never returns -- leaves no line at all, which is exactly what the 623 freeze left us with: the renderer
// idle, every guest thread parked, and not one line naming what they were parked on. This keeps a small table of waits
// in progress, filled on entry and cleared on return, and a scan the alive sampler runs every 2 s: an entry older than
// kStuckMs prints when it crosses the threshold and again every kRepeatMs with its rising age, so a stall names its own
// wait, thread and call while it is still stuck. Normal play pays no lines (nothing passes kStuckMs) and one store per
// wait; the scan is 64 relaxed loads every 2 s. Pairing: the "call %llu" here is the same number the returning
// "[wait] ... call N took M ms" line carries, so entry and exit match without changing that line's format.
constexpr long long kStuckMs = 1000;   // a wait this long is worth naming while it is still running
constexpr long long kRepeatMs = 5000;  // and again at this interval, with its new age
constexpr int kInFlightSlots = 64;     // one per waiting thread; a 65th thread shares a slot
constexpr int kStuckSayCap = 12;       // per wait, so a wedged thread cannot flood the log

struct InFlightWait {
    std::atomic<const char*> name{nullptr};
    std::atomic<uint32_t> handle{0};
    std::atomic<unsigned long long> seq{0};
    std::atomic<unsigned long> tid{0};
    std::atomic<long long> start_ms{0};  // 0: slot free
    std::atomic<long long> said_ms{0};   // age of the last report, 0: none yet
    std::atomic<int> said_count{0};
};
InFlightWait g_inflight[kInFlightSlots];
std::atomic<unsigned> g_inflight_next{0};
thread_local int t_inflight_slot = -1;

long long MonotonicMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

unsigned long HostTid() {
#ifdef __ANDROID__
    return static_cast<unsigned long>(gettid());
#else
    return static_cast<unsigned long>(::syscall(SYS_gettid));
#endif
}

void InFlightBegin(const char* name, uint32_t handle, unsigned long long seq) {
    if (t_inflight_slot < 0)
        t_inflight_slot =
            static_cast<int>(g_inflight_next.fetch_add(1, std::memory_order_relaxed) % kInFlightSlots);
    InFlightWait& s = g_inflight[t_inflight_slot];
    s.name.store(name, std::memory_order_relaxed);
    s.handle.store(handle, std::memory_order_relaxed);
    s.seq.store(seq, std::memory_order_relaxed);
    s.tid.store(HostTid(), std::memory_order_relaxed);
    s.said_ms.store(0, std::memory_order_relaxed);
    s.said_count.store(0, std::memory_order_relaxed);
    s.start_ms.store(MonotonicMs(), std::memory_order_release);
}

void InFlightEnd() {
    if (t_inflight_slot < 0)
        return;
    g_inflight[t_inflight_slot].start_ms.store(0, std::memory_order_release);
}

// The scan itself, in the anonymous namespace so it can read the table; TW2_WaitStuckScan below is the C entry.
void WaitStuckScanImpl() {
    const long long now = MonotonicMs();
    for (int i = 0; i < kInFlightSlots; ++i) {
        InFlightWait& s = g_inflight[i];
        const long long start = s.start_ms.load(std::memory_order_acquire);
        if (start == 0)
            continue;
        const long long age = now - start;
        if (age < kStuckMs)
            continue;
        if (s.said_count.load(std::memory_order_relaxed) >= kStuckSayCap)
            continue;
        const long long said = s.said_ms.load(std::memory_order_relaxed);
        if (said != 0 && age - said < kRepeatMs)
            continue;
        s.said_ms.store(age, std::memory_order_relaxed);
        s.said_count.fetch_add(1, std::memory_order_relaxed);
        const uint32_t handle = s.handle.load(std::memory_order_relaxed);
        LOGI("[wait-stuck] tid %lu %s(0x%08X, %s) call %llu still in progress %lld ms, no return yet",
             s.tid.load(std::memory_order_relaxed), s.name.load(std::memory_order_relaxed), handle, KindOf(handle),
             s.seq.load(std::memory_order_relaxed), age);
    }
}

void NoteSignal(const char* name, uint32_t handle, unsigned long long n) {
    if (n <= kFirstCalls || (n % kEvery) == 0) {
        LOGI("[wait] %s(0x%08X, %s) call %llu", name, handle, KindOf(handle), n);
    }
}

// 586: who releases the job semaphore the main thread parks on after
// loading (583: F800014C, last release then silence; F80000E4 class
// likewise). Sampled to those handle classes only, capped, with guest
// caller lr + host tid - producer identity was inference without this.
// 590: the shared 400 cap was spent in the menus (E4 alone passed call
// 29,500 by loading in 587), so the transition releases that name the
// producer were never logged; and 589's main parked on F8000158 with
// F8000218 on F8000230, handles this never watched. Per-handle bucket:
// first 8, then at most 1 per 5 s, and always a release that breaks
// >2 s of silence on that handle (the transition release).
// 592 (audit D + job submission): job workers register their start (+0xC) / done (+8) semaphore
// handles here (tw2de_job_check.cpp, at worker-loop entry), so a release of a start semaphore --
// the submission event itself -- is logged with its producer lr even though its handle value is
// not one of the fixed traced set, and a worker that exits or is never submitted to is separable
// from one that is merely idle. Registry is append/update only, read lock-free on the release path.
struct JobSemaphore {
    std::atomic<uint32_t> worker{0};
    std::atomic<uint32_t> start{0};
    std::atomic<uint32_t> done{0};
};
constexpr int kMaxJobWorkers = 32;
JobSemaphore g_job_semaphores[kMaxJobWorkers];
std::atomic<int> g_job_worker_count{0};

// 595 (audit C): role-based traced handles. The fixed low-16 set below is
// handle-number brittle: 594's main parked on F8000150 and its phase thread
// on F8000224, neither traced, so the transition releases went unlogged.
// The host ticker (src/rex_boot.cpp) now publishes the actual wait handle of
// every guest thread parked in the wait return (lr 8288DDF8), tagged with
// that thread's handle, and releases of those handles are traced by role
// whatever their number. Append/update only, read lock-free on release path.
struct RoleHandle {
    std::atomic<uint32_t> handle{0};
    std::atomic<uint32_t> thread{0};
};
constexpr int kMaxRoleHandles = 64;
RoleHandle g_role_handles[kMaxRoleHandles];
std::atomic<int> g_role_handle_count{0};

}  // namespace

// tw2de (2026-12-27, rev 7): the alive sampler's entry point, outside the anonymous namespace so it has external
// linkage. Never called from a wait, so it cannot re-enter the table it reads.
extern "C" void TW2_WaitStuckScan() {
    WaitStuckScanImpl();
}

extern "C" void TW2_RegisterJobSemaphore(uint32_t worker, uint32_t start, uint32_t done) {
    if (!worker) return;
    const int n = g_job_worker_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n && i < kMaxJobWorkers; ++i) {
        if (g_job_semaphores[i].worker.load(std::memory_order_relaxed) == worker) {
            // 597 (596 audit defect 4): a constructor-race registration with
            // zero handles must not erase a good one.
            if (start != 0)
                g_job_semaphores[i].start.store(start, std::memory_order_relaxed);
            if (done != 0)
                g_job_semaphores[i].done.store(done, std::memory_order_relaxed);
            return;
        }
    }
    const int slot = g_job_worker_count.fetch_add(1, std::memory_order_relaxed);
    if (slot < kMaxJobWorkers) {
        g_job_semaphores[slot].worker.store(worker, std::memory_order_relaxed);
        g_job_semaphores[slot].start.store(start, std::memory_order_relaxed);
        g_job_semaphores[slot].done.store(done, std::memory_order_relaxed);
    }
}

extern "C" void TW2_TraceRoleHandle(uint32_t handle, uint32_t thread) {
    if (!handle) return;
    const int n = g_role_handle_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n && i < kMaxRoleHandles; ++i) {
        if (g_role_handles[i].handle.load(std::memory_order_relaxed) == handle) {
            g_role_handles[i].thread.store(thread, std::memory_order_relaxed);
            return;
        }
    }
    const int slot = g_role_handle_count.fetch_add(1, std::memory_order_relaxed);
    if (slot < kMaxRoleHandles) {
        g_role_handles[slot].thread.store(thread, std::memory_order_relaxed);
        g_role_handles[slot].handle.store(handle, std::memory_order_relaxed);
    }
}

namespace {

// release_count/prev_count/status are the NtReleaseSemaphore arguments/result (592, audit D):
// before, only the caller lr was logged, so a release that FAILED (count would exceed the
// maximum, recycled/wrong handle) was invisible and looked exactly like a successful submission.
// prev_count is 0xFFFFFFFF when the guest passed no PreviousCount pointer / not a semaphore.
void NoteSignalCaller(const char* name, uint32_t handle, unsigned long long n,
                      uint32_t caller_lr, uint32_t release_count, uint32_t prev_count,
                      uint32_t status) {
    const uint32_t low = handle & 0xFFFFu;
    int slot = -1;
    const char* job_role = nullptr;
    uint32_t job_worker = 0;
    if (low == 0x014Cu) slot = 0;
    else if (low == 0x00E4u) slot = 1;
    else if (low == 0x0158u) slot = 2;
    else if (low == 0x0230u) slot = 3;
    else if (low == 0x0218u) slot = 4;  // 591: Instinct traced set
    // 595: role-traced handles (ticker-published wait handles) outrank the
    // fixed-number set for slot purposes; the fixed set stays as a fallback.
    uint32_t role_thread = 0;
    const int roles = g_role_handle_count.load(std::memory_order_relaxed);
    for (int i = 0; i < roles && i < kMaxRoleHandles; ++i) {
        if (handle != 0 && handle == g_role_handles[i].handle.load(std::memory_order_relaxed)) {
            role_thread = g_role_handles[i].thread.load(std::memory_order_relaxed);
            slot = 5 + kMaxJobWorkers * 2 + i;
            break;
        }
    }
    const int workers = g_job_worker_count.load(std::memory_order_relaxed);
    for (int i = 0; i < workers && i < kMaxJobWorkers; ++i) {
        const uint32_t start = g_job_semaphores[i].start.load(std::memory_order_relaxed);
        const uint32_t done = g_job_semaphores[i].done.load(std::memory_order_relaxed);
        if (handle != 0 && handle == start) {
            job_role = "job-start";
            job_worker = g_job_semaphores[i].worker.load(std::memory_order_relaxed);
            if (slot < 0) slot = 5 + i * 2;
            break;
        }
        if (handle != 0 && handle == done) {
            job_role = "job-done";
            job_worker = g_job_semaphores[i].worker.load(std::memory_order_relaxed);
            if (slot < 0) slot = 5 + i * 2 + 1;
            break;
        }
    }
    if (slot < 0) {
        return;
    }
    constexpr int kSlots = 5 + kMaxJobWorkers * 2 + kMaxRoleHandles;
    static std::atomic<unsigned> said[kSlots]{};
    static std::atomic<int64_t> last_logged_ms[kSlots]{};
    static std::atomic<int64_t> last_release_ms[kSlots]{};
    static std::atomic<unsigned> failed_said{0};
    const int64_t now_ms = int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    const int64_t prev_release = last_release_ms[slot].exchange(now_ms, std::memory_order_relaxed);
    const unsigned count = said[slot].fetch_add(1, std::memory_order_relaxed);
    const int64_t prev_logged = last_logged_ms[slot].load(std::memory_order_relaxed);
    const bool silence_break = prev_release != 0 && now_ms - prev_release > 2000;
    const bool failed = status != 0;
    // Job submission lines bucket at 1 s (fixed traced handles keep 5 s): the last submission
    // before a freeze must not be suppressed by a line logged seconds earlier.
    // 595 (audit C/E): the E4 heartbeat (slot 1, ~210k releases) buckets at
    // 10 s; silence-break and failed releases still always log.
    const int64_t bucket_ms = job_role ? 1000 : (slot == 1 ? 10000 : 5000);
    if (count >= 8 && !silence_break && !(failed && failed_said.fetch_add(1, std::memory_order_relaxed) < 64) &&
        now_ms - prev_logged < bucket_ms) {
        return;
    }
    last_logged_ms[slot].store(now_ms, std::memory_order_relaxed);
    LOGI("[stall] %s(0x%08X) call %llu released by guest lr 0x%08X host tid %zu release_count %u prev_count %u "
         "status 0x%08X%s%s worker 0x%08X role_thread 0x%08X%s",
         name, handle, n, caller_lr,
         static_cast<size_t>(::syscall(SYS_gettid)), release_count, prev_count, status,
         failed ? " FAILED" : "", job_role ? " " : "", job_worker, role_thread,
         silence_break ? " (silence break)" : "");
    if (job_role) {
        // Role on its own grep-able line prefix is in the format above via worker; name it plainly too.
        LOGI("[jobs] %s semaphore 0x%08X worker 0x%08X released by guest lr 0x%08X status 0x%08X%s", job_role,
             handle, job_worker, caller_lr, status, silence_break ? " (silence break)" : "");
    }
}

}  // namespace

// Waits: time the call, then hand it to the SDK. r3 is the object (or, for KeWaitForMultipleObjects, the count).
// alertable_reg is the PPC register carrying the BOOLEAN Alertable argument, 0 when the shape has none/unknown:
// KeWaitForSingleObject(Object, Reason, Mode, Alertable=r6, Timeout=r7);
// NtWaitForSingleObjectEx(Handle, Mode, Alertable=r5, Timeout=r6);
// KeWaitForMultipleObjects(Count, Objects, Type, Reason, Mode, Alertable=r8, Timeout=r9);
// KeDelayExecutionThread(Mode, Alertable=r4, Interval=r5) -- r3 is the mode there, not a handle.
#define TW2_WAIT_PASS(import, alertable_reg)                                                     \
    extern "C" void __imp__##import(PPCContext& ctx, uint8_t* base);                             \
    extern "C" void Tw2Ovr##import(PPCContext& ctx, uint8_t* base) {                             \
        static std::atomic<unsigned long long> calls{0};                                         \
        static std::atomic<unsigned long long> seen[kMaxHandles];                                \
        static std::atomic<unsigned> alertable_said{0};                                          \
        const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;           \
        const uint32_t args[8] = {static_cast<uint32_t>(ctx.r3.u64),                             \
                                  static_cast<uint32_t>(ctx.r4.u64),                             \
                                  static_cast<uint32_t>(ctx.r5.u64),                             \
                                  static_cast<uint32_t>(ctx.r6.u64),                             \
                                  static_cast<uint32_t>(ctx.r7.u64),                             \
                                  static_cast<uint32_t>(ctx.r8.u64),                             \
                                  static_cast<uint32_t>(ctx.r9.u64),                             \
                                  static_cast<uint32_t>(ctx.r10.u64)};                           \
        const uint32_t handle = args[0];                                                         \
        const bool alertable = (alertable_reg) >= 3 && args[(alertable_reg) - 3] != 0;           \
        bool first_on_handle = false;                                                            \
        const int slots = g_handle_count.load(std::memory_order_relaxed);                        \
        for (int i = 0; i < slots && i < kMaxHandles; ++i) {                                     \
            if (g_handles[i].handle == handle) {                                                  \
                first_on_handle = seen[i].fetch_add(1, std::memory_order_relaxed) == 0;           \
                break;                                                                            \
            }                                                                                     \
        }                                                                                         \
        const bool alertable_say =                                                               \
            alertable && alertable_said.fetch_add(1, std::memory_order_relaxed) < 64;            \
        Tw2XamCheckPending();                                                                  \
        NoteWaitEntry(#import, handle, n, first_on_handle, alertable, alertable_say, args);      \
        InFlightBegin(#import, handle, n);                                                       \
        const auto t0 = std::chrono::steady_clock::now();                                         \
        __imp__##import(ctx, base);                                                               \
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(                \
                                 std::chrono::steady_clock::now() - t0).count();                   \
        InFlightEnd();                                                                            \
        NoteWait(#import, handle, n, ms, first_on_handle, alertable,                             \
                 static_cast<uint32_t>(ctx.r3.u64));                                              \
    }

// Signals: count them, so "nothing ever signals that object" is visible.
// 592 (audit D): is_semaphore captures NtReleaseSemaphore(Handle, ReleaseCount=r4,
// PreviousCount*=r5) and its NTSTATUS result in r3 after the call.
#define TW2_SIGNAL_PASS_EX(import, is_semaphore)                                                 \
    extern "C" void __imp__##import(PPCContext& ctx, uint8_t* base);                             \
    extern "C" void Tw2Ovr##import(PPCContext& ctx, uint8_t* base) {                             \
        static std::atomic<unsigned long long> calls{0};                                         \
        const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;           \
        const uint32_t handle = static_cast<uint32_t>(ctx.r3.u64);                               \
        const uint32_t caller_lr = static_cast<uint32_t>(ctx.lr);                                 \
        const uint32_t release_count = (is_semaphore) ? static_cast<uint32_t>(ctx.r4.u64) : 0;    \
        const uint32_t prev_ptr = (is_semaphore) ? static_cast<uint32_t>(ctx.r5.u64) : 0;         \
        __imp__##import(ctx, base);                                                               \
        const uint32_t status = static_cast<uint32_t>(ctx.r3.u64);                               \
        const uint32_t prev_count =                                                               \
            (base && prev_ptr >= 0x1000u) ? ReadGuestU32(base, prev_ptr) : 0xFFFFFFFFu;           \
        NoteSignal(#import, handle, n);                                                           \
        NoteSignalCaller(#import, handle, n, caller_lr, release_count, prev_count,               \
                         (is_semaphore) ? status : 0);                                            \
    }
#define TW2_SIGNAL_PASS(import) TW2_SIGNAL_PASS_EX(import, false)

// Creations: record the handle the guest got back, so a later wait names its object.
#define TW2_CREATE_PASS(import, kind)                                                            \
    extern "C" void __imp__##import(PPCContext& ctx, uint8_t* base);                             \
    extern "C" void Tw2Ovr##import(PPCContext& ctx, uint8_t* base) {                             \
        const uint32_t out_ptr = static_cast<uint32_t>(ctx.r3.u64);                              \
        __imp__##import(ctx, base);                                                               \
        const uint32_t status = static_cast<uint32_t>(ctx.r3.u64);                               \
        if (base && out_ptr >= 0x1000u) {                                                         \
            const uint32_t handle = ReadGuestU32(base, out_ptr);                                  \
            RememberHandle(handle, kind);                                                         \
            LOGI("[wait] created %s handle 0x%08X (status 0x%08X)", kind, handle, status);         \
        }                                                                                         \
    }

TW2_WAIT_PASS(KeWaitForSingleObject, 6)
TW2_WAIT_PASS(NtWaitForSingleObjectEx, 5)
TW2_WAIT_PASS(KeWaitForMultipleObjects, 8)
TW2_WAIT_PASS(KeDelayExecutionThread, 4)
TW2_WAIT_PASS(XamTaskSchedule, 0)

TW2_SIGNAL_PASS(KeSetEvent)
TW2_SIGNAL_PASS(NtSetEvent)
TW2_SIGNAL_PASS(KeResetEvent)
TW2_SIGNAL_PASS(NtClearEvent)
TW2_SIGNAL_PASS_EX(NtReleaseSemaphore, true)
TW2_SIGNAL_PASS(NtReleaseMutant)
// F42: KeInsertQueueApc(KAPC* r3, arg1 r4, arg2 r5, increment r6) gets
// a real dump instead of the signal pass's handle-only line. Whether
// the guest/SDK ever queues an APC -- and with what normal routine --
// is the evidence that decides if IO-APC delivery (EnqueueApc exists
// in the SDK header) is needed at all; the KAPC words name it:
// thread_ptr +4, kernel_routine +16, normal_routine +24,
// normal_context +28 (rex/system/xthread.h XAPC). Pass-through only.
extern "C" void __imp__KeInsertQueueApc(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrKeInsertQueueApc(PPCContext& ctx, uint8_t* base) {
    static std::atomic<unsigned long long> calls{0};
    const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t apc = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t arg1 = static_cast<uint32_t>(ctx.r4.u64);
    const uint32_t arg2 = static_cast<uint32_t>(ctx.r5.u64);
    uint32_t thread_ptr = 0, kernel_routine = 0, normal_routine = 0, normal_context = 0;
    if (base && apc >= 0x1000u) {
        thread_ptr = ReadGuestU32(base, apc + 4);
        kernel_routine = ReadGuestU32(base, apc + 16);
        normal_routine = ReadGuestU32(base, apc + 24);
        normal_context = ReadGuestU32(base, apc + 28);
    }
    __imp__KeInsertQueueApc(ctx, base);
    if (n <= 16 || (n % 1000) == 0) {
        LOGI("[apc] KeInsertQueueApc #%llu apc 0x%08X thread 0x%08X kernel 0x%08X normal 0x%08X ctx 0x%08X arg1 "
             "0x%08X arg2 0x%08X -> 0x%08X",
             n, apc, thread_ptr, kernel_routine, normal_routine, normal_context, arg1, arg2,
             static_cast<uint32_t>(ctx.r3.u64));
    }
}
TW2_SIGNAL_PASS(KeInsertQueueDpc)
TW2_SIGNAL_PASS(XAudioSubmitRenderDriverFrame)

TW2_CREATE_PASS(NtCreateEvent, "event")
TW2_CREATE_PASS(NtCreateSemaphore, "semaphore")
TW2_CREATE_PASS(NtCreateMutant, "mutant")

// Display and present path. The SDK answers most of the Vd* imports with a silent no-op (VdSetDisplayMode returns
// 0 and sets nothing, VdInitializeEngines returns 1, VdShutdownEngines is empty), so a guest that stops between
// "config loaded" and "first frame" leaves no trace in the log at all. These wrappers name the call and hand it
// straight to the SDK function: behaviour is unchanged, and what they add is the line that says the guest got this
// far. The two that can run every frame are logged sparsely.
#define TW2_TRACE_PASS(import)                                                                   \
    extern "C" void __imp__##import(PPCContext& ctx, uint8_t* base);                             \
    extern "C" void Tw2Ovr##import(PPCContext& ctx, uint8_t* base) {                             \
        static std::atomic<unsigned long long> calls{0};                                         \
        const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;           \
        if (n <= 3 || (n % 600) == 0) {                                                          \
            LOGI("[gpu] %s call %llu (r3=0x%08X r4=0x%08X r5=0x%08X)", #import, n,                \
                 static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r4.u64),            \
                 static_cast<uint32_t>(ctx.r5.u64));                                              \
        }                                                                                         \
        __imp__##import(ctx, base);                                                               \
    }

TW2_TRACE_PASS(VdSwap)
TW2_TRACE_PASS(VdSetDisplayMode)
TW2_TRACE_PASS(VdSetDisplayModeOverride)
TW2_TRACE_PASS(VdInitializeEngines)
TW2_TRACE_PASS(VdShutdownEngines)
TW2_TRACE_PASS(VdEnableDisableClockGating)
TW2_TRACE_PASS(VdRetrainEDRAM)
TW2_TRACE_PASS(VdRetrainEDRAMWorker)
TW2_TRACE_PASS(VdIsHSIOTrainingSucceeded)
TW2_TRACE_PASS(VdSetSystemCommandBufferGpuIdentifierAddress)
// tw2de (2026-12-17): the graphics interrupt callback, kept instead of dropped. On the console the GPU's vblank
// interrupt calls this once a frame with the context the title gave it; this port has no GPU interrupt, so the
// vblank pump in renut_engine/gpu/d3d/hooks/device.cpp calls it. Until now the wrapper below was a trace pass that
// handed the call to the SDK's no-op, so the title's registration went nowhere and nothing in guest memory held a
// vblank callback - which is why device+16948 read 0 on every run.
namespace {
std::atomic<uint32_t> g_gfx_interrupt_callback{0};
std::atomic<uint32_t> g_gfx_interrupt_context{0};
}  // namespace
extern "C" uint32_t TW2_GraphicsInterruptCallback() {
    return g_gfx_interrupt_callback.load(std::memory_order_acquire);
}
extern "C" uint32_t TW2_GraphicsInterruptContext() {
    return g_gfx_interrupt_context.load(std::memory_order_acquire);
}
extern "C" void __imp__VdSetGraphicsInterruptCallback(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrVdSetGraphicsInterruptCallback(PPCContext& ctx, uint8_t* base) {
    const uint32_t callback = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t context = static_cast<uint32_t>(ctx.r4.u64);
    g_gfx_interrupt_callback.store(callback, std::memory_order_release);
    g_gfx_interrupt_context.store(context, std::memory_order_release);
    LOGI("[gpu] VdSetGraphicsInterruptCallback: callback 0x%08X, context 0x%08X (the vblank pump calls it)", callback,
         context);
    __imp__VdSetGraphicsInterruptCallback(ctx, base);
}

TW2_TRACE_PASS(VdCallGraphicsNotificationRoutines)
TW2_TRACE_PASS(VdQueryVideoMode)
TW2_TRACE_PASS(VdQueryVideoFlags)
TW2_TRACE_PASS(VdGetCurrentDisplayInformation)
TW2_TRACE_PASS(VdGetCurrentDisplayGamma)
TW2_TRACE_PASS(VdPersistDisplay)
TW2_TRACE_PASS(VdGetSystemCommandBuffer)
TW2_TRACE_PASS(VdInitializeRingBuffer)
TW2_TRACE_PASS(VdEnableRingBufferRPtrWriteBack)
TW2_TRACE_PASS(VdInitializeScalerCommandBuffer)

// Batch 3 (beyond-menu save/profile): profile/content/XAM async visibility, upgraded
// by F45 from log-at-return to the F37 completion contract. The old pass guessed the
// overlapped block was whichever watched argument, read hEvent at +16 (that word is
// the completion routine; event is +12, rex/system/xio.h XAM_OVERLAPPED), never saw
// the two overlapped arguments that arrive on the guest stack
// (XamUserReadProfileSettings / XamShowMessageBoxUI, 9th argument), and never
// re-read the block after return, so pending-forever and completed looked identical
// and F39's decisive line (InternalLow stuck 0x103 -- wrong constant, pending is
// 997, and the guest does not import XGetOverlappedResult) could never fire.
//
// Now each async import names its overlapped argument index (verified against the
// Xenia signatures; -1 = synchronous shape, including XGetOverlappedResult whose
// r3 block is being read and must not be stamped). The result word is stamped 997
// before the SDK call, the return is classified
// (tw2_real_fix::ClassifyXamCompletion), a final return with the stamp still in
// place is repaired (result word written; event signalled on success only, see
// tw2_real_fix.h), and a deferred pending block is registered and re-read on
// wait/yield/XAM entry until it completes or ages into a still-pending line.
// No completion is fabricated for a genuinely pending op and no completion
// routine is called from here: that delivery needs APC machinery and device
// evidence first (F39/F42), so the repair/pending lines name the routine.
extern "C" void __imp__NtSetEvent(PPCContext& ctx, uint8_t* base);
namespace {

bool XamWatchedAddr(uint32_t addr) {
    return (addr >= 0x40000000u && addr < 0x50000000u) ||   // guest heap
           (addr >= 0x70000000u && addr < 0x80000000u) ||   // guest stacks
           (addr >= 0x82000000u && addr < 0x84000000u);     // image .data
}

int64_t XamNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct XamPendingEntry {
    bool active = false;
    const char* name = nullptr;
    uint32_t overlapped = 0;
    uint32_t event = 0;
    uint32_t routine = 0;
    int64_t start_ms = 0;
    int64_t last_said_age_ms = -1;
    uint8_t* base = nullptr;
};
constexpr int kXamPendingSlots = 16;
XamPendingEntry g_xam_pending[kXamPendingSlots];
std::mutex g_xam_pending_mutex;
std::atomic<int> g_xam_pending_count{0};
std::atomic<int64_t> g_xam_pending_last_check_ms{0};

bool Tw2XamRegisterPending(const char* name, uint32_t overlapped, uint32_t event,
                           uint32_t routine, uint8_t* base) {
    std::lock_guard<std::mutex> lock(g_xam_pending_mutex);
    XamPendingEntry* slot = nullptr;
    for (auto& e : g_xam_pending) {
        if (e.active && e.overlapped == overlapped) {
            slot = &e;  // block reused: the newest op owns the watch
            break;
        }
        if (!e.active && slot == nullptr) slot = &e;
    }
    if (slot == nullptr) return false;
    if (!slot->active) g_xam_pending_count.fetch_add(1, std::memory_order_relaxed);
    *slot = XamPendingEntry{true, name, overlapped, event, routine, XamNowMs(), -1, base};
    return true;
}

void Tw2XamForgetPending(uint32_t overlapped) {
    std::lock_guard<std::mutex> lock(g_xam_pending_mutex);
    for (auto& e : g_xam_pending) {
        if (e.active && e.overlapped == overlapped) {
            e.active = false;
            g_xam_pending_count.fetch_add(-1, std::memory_order_relaxed);
        }
    }
}

}  // namespace

namespace {
void Tw2XamCheckPending() {
    if (g_xam_pending_count.load(std::memory_order_relaxed) <= 0) return;
    const int64_t now = XamNowMs();
    int64_t last = g_xam_pending_last_check_ms.load(std::memory_order_relaxed);
    if (now - last < 1000) return;
    if (!g_xam_pending_last_check_ms.compare_exchange_strong(last, now,
                                                             std::memory_order_relaxed)) {
        return;  // another thread is checking
    }
    char lines[kXamPendingSlots][256];
    int line_count = 0;
    {
        std::lock_guard<std::mutex> lock(g_xam_pending_mutex);
        for (auto& e : g_xam_pending) {
            if (!e.active || e.base == nullptr) continue;
            const uint32_t block_result = ReadGuestU32(e.base, e.overlapped);
            const int64_t age = now - e.start_ms;
            if (block_result != tw2_real_fix::kXamErrorIoPending) {
                std::snprintf(lines[line_count++], sizeof(lines[0]),
                              "[xam] %s overlapped 0x%08X completed after %lld ms: result %u "
                              "length %u extended %u event 0x%08X routine 0x%08X",
                              e.name, e.overlapped, static_cast<long long>(age), block_result,
                              ReadGuestU32(e.base, e.overlapped + tw2_real_fix::kXamOverlappedLengthOffset),
                              ReadGuestU32(e.base, e.overlapped + tw2_real_fix::kXamOverlappedExtendedErrorOffset),
                              e.event, e.routine);
                e.active = false;
                g_xam_pending_count.fetch_add(-1, std::memory_order_relaxed);
            } else if (tw2_real_fix::XamPendingShouldLog(age, e.last_said_age_ms)) {
                e.last_said_age_ms = age;
                std::snprintf(lines[line_count++], sizeof(lines[0]),
                              "[xam] %s overlapped 0x%08X still pending after %lld ms: result 997 "
                              "event 0x%08X routine 0x%08X (a guest wait/poll on this block is "
                              "the stall shape)",
                              e.name, e.overlapped, static_cast<long long>(age), e.event,
                              e.routine);
            }
        }
    }
    for (int i = 0; i < line_count; ++i) LOGI("%s", lines[i]);
}
}  // namespace

#define TW2_XAM_TRACE_PASS(import, overlapped_arg)                                               \
    extern "C" void __imp__##import(PPCContext& ctx, uint8_t* base);                             \
    extern "C" void Tw2Ovr##import(PPCContext& ctx, uint8_t* base) {                             \
        static std::atomic<unsigned long long> calls{0};                                         \
        static std::atomic<unsigned> pending_said{0};                                            \
        static std::atomic<unsigned> repair_said{0};                                             \
        const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;           \
        const uint32_t args[8] = {static_cast<uint32_t>(ctx.r3.u64),                             \
                                  static_cast<uint32_t>(ctx.r4.u64),                             \
                                  static_cast<uint32_t>(ctx.r5.u64),                             \
                                  static_cast<uint32_t>(ctx.r6.u64),                             \
                                  static_cast<uint32_t>(ctx.r7.u64),                             \
                                  static_cast<uint32_t>(ctx.r8.u64),                             \
                                  static_cast<uint32_t>(ctx.r9.u64),                             \
                                  static_cast<uint32_t>(ctx.r10.u64)};                           \
        Tw2XamCheckPending();                                                                    \
        uint32_t before[8] = {};                                                                 \
        bool watched[8] = {};                                                                    \
        for (int i = 0; i < 8; ++i) {                                                            \
            watched[i] = base != nullptr && XamWatchedAddr(args[i]);                             \
            if (watched[i]) before[i] = ReadGuestU32(base, args[i]);                             \
        }                                                                                        \
        /* F45: resolve the real overlapped argument (register or guest stack). */               \
        uint32_t overlapped = 0;                                                                 \
        if ((overlapped_arg) >= 0 && base != nullptr) {                                          \
            overlapped = (overlapped_arg) < 8                                                    \
                             ? args[overlapped_arg]                                              \
                             : ReadGuestU32(base, static_cast<uint32_t>(ctx.r1.u64) +            \
                                                      tw2_real_fix::XamStackArgOffset(           \
                                                          static_cast<uint32_t>(overlapped_arg))); \
        }                                                                                        \
        const bool has_overlapped = overlapped != 0 && base != nullptr &&                        \
                                    XamWatchedAddr(overlapped);                                  \
        uint32_t ov_prev = 0, ov_event = 0, ov_routine = 0;                                      \
        if (has_overlapped) {                                                                    \
            ov_prev = ReadGuestU32(base, overlapped);                                            \
            ov_event = ReadGuestU32(base, overlapped + tw2_real_fix::kXamOverlappedEventOffset); \
            ov_routine =                                                                         \
                ReadGuestU32(base, overlapped + tw2_real_fix::kXamOverlappedRoutineOffset);      \
            Tw2XamForgetPending(overlapped);                                                     \
            WriteGuestU32(base, overlapped, tw2_real_fix::kXamErrorIoPending);                   \
        }                                                                                        \
        const auto t0 = std::chrono::steady_clock::now();                                        \
        __imp__##import(ctx, base);                                                               \
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(              \
                                 std::chrono::steady_clock::now() - t0).count();                 \
        const uint32_t result = static_cast<uint32_t>(ctx.r3.u64);                               \
        const uint32_t block_after =                                                             \
            has_overlapped ? ReadGuestU32(base, overlapped) : 0;                                 \
        const tw2_real_fix::XamCompletion completion = tw2_real_fix::ClassifyXamCompletion(       \
            has_overlapped, result, block_after);                                                \
        bool repaired = false;                                                                   \
        bool signalled = false;                                                                  \
        if (completion == tw2_real_fix::XamCompletion::kRepairFinal) {                           \
            WriteGuestU32(base, overlapped, result);                                             \
            repaired = true;                                                                     \
            if (tw2_real_fix::XamRepairSignalsEvent(result, ov_event)) {                         \
                const uint64_t saved_r3 = ctx.r3.u64;                                            \
                const uint64_t saved_r4 = ctx.r4.u64;                                            \
                ctx.r3.u64 = ov_event;                                                           \
                ctx.r4.u64 = 0;                                                                  \
                __imp__NtSetEvent(ctx, base);                                                    \
                ctx.r3.u64 = saved_r3;                                                           \
                ctx.r4.u64 = saved_r4;                                                           \
                signalled = true;                                                                \
            }                                                                                    \
        }                                                                                        \
        bool registered = false;                                                                 \
        if (completion == tw2_real_fix::XamCompletion::kPendingDeferred) {                       \
            registered = Tw2XamRegisterPending(#import, overlapped, ov_event, ov_routine, base); \
        }                                                                                        \
        const bool pending = result == tw2_real_fix::kXamErrorIoPending;                         \
        const bool incomplete = result == tw2_real_fix::kXamErrorIoIncomplete;                   \
        const bool say = n <= 8 || (n % 100) == 0 || ms >= 100 ||                                \
                         ((pending || incomplete) &&                                              \
                          pending_said.fetch_add(1, std::memory_order_relaxed) < 64) ||          \
                         (repaired &&                                                            \
                          repair_said.fetch_add(1, std::memory_order_relaxed) < 16);             \
        if (say) {                                                                               \
            char wrote[256] = {};                                                                \
            size_t used = 0;                                                                     \
            for (int i = 0; i < 8; ++i) {                                                        \
                if (!watched[i]) continue;                                                       \
                const uint32_t after = ReadGuestU32(base, args[i]);                              \
                if (after == before[i]) continue;                                                \
                const int w = std::snprintf(wrote + used, sizeof(wrote) - used,                 \
                                            " r%d->%08X:%08X->%08X", i + 3, args[i], before[i],   \
                                            after);                                              \
                if (w <= 0 || static_cast<size_t>(w) >= sizeof(wrote) - used) break;             \
                used += static_cast<size_t>(w);                                                  \
            }                                                                                    \
            char ov[192] = {};                                                                   \
            if ((overlapped_arg) >= 0) {                                                         \
                std::snprintf(ov, sizeof(ov),                                                    \
                              " overlapped %08X prev %u event %08X routine %08X class %s%s%s",   \
                              overlapped, ov_prev, ov_event, ov_routine,                          \
                              tw2_real_fix::XamCompletionName(completion),                        \
                              repaired ? (signalled ? " repaired+signalled" : " repaired") : "", \
                              completion == tw2_real_fix::XamCompletion::kPendingDeferred         \
                                  ? (registered ? " watching" : " registry-full")                 \
                                  : "");                                                         \
            }                                                                                    \
            LOGI("[xam] %s call %llu (r3=%08X r4=%08X r5=%08X r6=%08X) -> %08X%s in %lld ms%s%s", \
                 #import, n, args[0], args[1], args[2], args[3], result,                         \
                 pending ? " PENDING" : incomplete ? " INCOMPLETE" : "", ms,                     \
                 wrote[0] ? wrote : " (no arg word written)", ov);                               \
            if (pending && has_overlapped) {                                                     \
                /* Labelled XAM_OVERLAPPED words: result/length/context/event/routine/          \
                   routine-context/extended-error. Event +12 is the handle a later             \
                   [wait] line must name; routine +16 is a guest callback owed on              \
                   completion. */                                                                \
                LOGI("[xam] %s PENDING overlapped %08X result %u length %u context %08X "        \
                     "event %08X routine %08X routine-ctx %08X extended %u",                     \
                     #import, overlapped, block_after,                                            \
                     ReadGuestU32(base, overlapped + tw2_real_fix::kXamOverlappedLengthOffset),  \
                     ReadGuestU32(base, overlapped + 8), ov_event, ov_routine,                   \
                     ReadGuestU32(base, overlapped +                                             \
                                        tw2_real_fix::kXamOverlappedRoutineContextOffset),       \
                     ReadGuestU32(base, overlapped +                                             \
                                        tw2_real_fix::kXamOverlappedExtendedErrorOffset));       \
            }                                                                                    \
        }                                                                                        \
    }

// Synchronous shapes first (overlapped_arg -1): signin/name/enumerator
// creation complete in the return value and out-params.
TW2_XAM_TRACE_PASS(XamUserGetSigninState, -1)
TW2_XAM_TRACE_PASS(XamUserGetSigninInfo, -1)
TW2_XAM_TRACE_PASS(XamUserGetXUID, -1)
TW2_XAM_TRACE_PASS(XamUserGetName, -1)
TW2_XAM_TRACE_PASS(XamContentCreateEnumerator, -1)
TW2_XAM_TRACE_PASS(XamContentCreateDeviceEnumerator, -1)
TW2_XAM_TRACE_PASS(XamShowSigninUI, -1)
TW2_XAM_TRACE_PASS(XamNotifyCreateListener, -1)
// Async shapes: overlapped argument index (0-based; 8 = guest stack).
TW2_XAM_TRACE_PASS(XamUserReadProfileSettings, 8)
TW2_XAM_TRACE_PASS(XamUserWriteProfileSettings, 4)
TW2_XAM_TRACE_PASS(XamContentCreate, 6)
TW2_XAM_TRACE_PASS(XamContentDelete, 2)
TW2_XAM_TRACE_PASS(XamContentClose, 1)
TW2_XAM_TRACE_PASS(XamContentGetDeviceState, 1)
TW2_XAM_TRACE_PASS(XamEnumerate, 5)
TW2_XAM_TRACE_PASS(XamShowDeviceSelectorUI, 5)
TW2_XAM_TRACE_PASS(XamShowMessageBoxUI, 8)
// The overlapped-completion read itself (block r3, result* r4, wait
// r5): never stamped, it observes the block F45 watches. The guest
// does not import it today (578 census); kept for completeness.
TW2_XAM_TRACE_PASS(XGetOverlappedResult, -1)

// Threads: the guest creates its worker pool in a burst just before it goes quiet, so when a wait names a thread
// handle the log should already say which entry point that thread runs and what it was handed.
// NTSTATUS ExCreateThread(PHANDLE pHandle, DWORD stack, LPDWORD pThreadId, PVOID XapiThreadStartup,
//                         LPTHREAD_START_ROUTINE pStartAddress, LPVOID pParameter, DWORD flags)
extern "C" void __imp__ExCreateThread(PPCContext& ctx, uint8_t* base);
// tw2de (2026-12-15): the guest-thread caller frame.
//
// The SDK starts every guest thread with r1 = the top of its stack (ThreadState's constructor sets r1 to stack_base,
// and the stack's top guard page begins exactly there). A thread's entry code is written for a caller that had already
// built a frame above r1 - on the console the thread startup did - so a write at a positive offset from r1 lands in
// that guard page, faults, and cannot be recovered: the runtime's only recovery is a guest physical heap lookup, the
// stack is not that heap, so the store is retried for ever. That is the 14:49 log: thread 0xF8000018 writing guest
// 0x70094C64, which is 0xC64 above a stack top, 156,404 times.
//
// The port already reserves exactly this frame for its own host threads before any guest call (kHostThreadCallerFrame
// in device.cpp, 0x2000). This does the same for every guest thread, at the only point the port owns: the creation.
// The thread is created suspended, its r1 is lowered by that frame, and it is resumed - which is the same call
// Create() would have made itself, in the same order, so nothing about the thread's start changes except where its
// stack pointer begins. Revert by deleting this block.
// tw2de (2026-12-17): the frame is per thread, sized from that thread's own stack.
//
// The prebuilt runtime already floors a guest thread stack at 0x4000 and honours a larger request. In
// kernel_xboxkrnl_xboxkrnl_threading.o, ExCreateThread_entry computes
//   add w8,w8,#0xfff ; and w10,w8,#0xfffff000 ; mov w9,#0x4000 ; cmp w10,#4,lsl#12 ; csel w9,w10,w9,hi
// and then caps the result against the module default, so a thread that asks for 0x2000 gets 0x4000. Taking a fixed
// 0x2000 from every thread therefore took half of the stack of the threads that asked for the least, and a frame that
// sits in the middle of a thread's own stack is not a caller frame at all: it is the guest's stack, moved.
//
// So the request is raised to what the guest's minimum plus this frame need (kGuestThreadStackFloor), and the frame
// actually taken is whatever the resulting stack can spare above kGuestThreadMinStack. Every thread is logged with
// the three numbers, so the next digest says what each thread really got instead of one constant for all of them.
// Revert by deleting this block and restoring the single subtraction.
constexpr uint32_t kGuestThreadCallerFrame = 0x2000;
constexpr uint32_t kGuestThreadMinStack = 0x4000;
constexpr uint32_t kGuestThreadStackFloor = kGuestThreadMinStack + kGuestThreadCallerFrame;
inline uint32_t Tw2RoundUpPage(uint32_t v) { return (v + 0xFFFu) & ~0xFFFu; }
extern "C" void Tw2OvrExCreateThread(PPCContext& ctx, uint8_t* base) {
    static std::atomic<unsigned long long> calls{0};
    const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t out_ptr = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t id_ptr = static_cast<uint32_t>(ctx.r5.u64);
    const uint32_t entry = static_cast<uint32_t>(ctx.r7.u64);
    const uint32_t param = static_cast<uint32_t>(ctx.r8.u64);
    const uint32_t flags = static_cast<uint32_t>(ctx.r9.u64);
    // 0x1 is X_CREATE_SUSPENDED. The guest's own suspended threads stay suspended; a thread the guest expects running
    // is held only long enough for the frame to be reserved below it.
    // F39/F42 guard (direct-rewrite readiness; still NOT in
    // DIRECT_CALLS): forcing SUSPENDED is only safe with a guaranteed
    // resume path. F39 required a usable pThreadId (NULL is legal);
    // F42 adds base!=nullptr and the handle out-param as a second,
    // independent lookup (object-table LookupObject<XThread> is
    // type-checked), covering tid written as 0. With neither out-param
    // readable the call forwards exactly as the guest made it.
    const auto frame_decision =
        tw2_real_fix::DecideThreadFrame(base != nullptr, out_ptr, id_ptr, flags);
    const bool can_frame = frame_decision.can_frame;
    const bool resume_after = frame_decision.resume_after;
    if (resume_after) ctx.r9.u64 = flags | 0x1u;
    // The stack this thread asks for, and the stack it will get: the runtime rounds up to a page and floors at
    // kGuestThreadMinStack. Ask for enough that the frame never comes out of the guest's own minimum.
    const uint32_t stack_request = static_cast<uint32_t>(ctx.r4.u64);
    uint32_t stack_need = Tw2RoundUpPage(stack_request);
    if (can_frame && stack_need < kGuestThreadStackFloor) {
        stack_need = kGuestThreadStackFloor;
        ctx.r4.u64 = stack_need;
    }
    __imp__ExCreateThread(ctx, base);
    const uint32_t status = static_cast<uint32_t>(ctx.r3.u64);
    if (status != 0) {
        // F39: failed creation -- handle/id out-params are not written,
        // so remembering/looking up/resuming on them acts on garbage.
        LOGI("[wait] created thread FAILED status 0x%08X entry 0x%08X param 0x%08X (call %llu)", status, entry,
             param, n);
        return;
    }
    uint32_t handle = 0;
    uint32_t tid = 0;
    if (base && out_ptr >= 0x1000u) handle = ReadGuestU32(base, out_ptr);
    if (base && id_ptr >= 0x1000u) tid = ReadGuestU32(base, id_ptr);
    RememberHandle(handle, "thread");
    uint32_t stack_top = 0;
    uint32_t frame = 0;
    // The frame, then the resume the guest expects. If the thread cannot be found the resume still happens: a thread
    // left suspended would be a worse failure than a missing frame.
    if (auto* kernel = rex::system::kernel_state()) {
        rex::system::object_ref<rex::system::XThread> thread =
            tid != 0 ? kernel->GetThreadByID(tid) : rex::system::object_ref<rex::system::XThread>();
        const char* found_via = thread ? "tid" : "none";
        if (!thread && handle != 0 && kernel->object_table() != nullptr) {
            // F42: tid written 0 / registry miss must not strand a
            // thread we forced suspended; the handle the guest got is
            // the same object through the type-checked table lookup.
            thread = kernel->object_table()->LookupObject<rex::system::XThread>(handle);
            if (thread) found_via = "handle";
        }
        if (thread) {
            auto* ts = thread->thread_state();
            if (ts != nullptr && ts->context() != nullptr) {
                stack_top = ts->context()->r1.u32;
                // Only lower r1 inside the guest stack range: a capped
                // stack or an unexpected r1 must not be pushed into a
                // guard page by a frame sized from the request alone.
                if (stack_top >= rex::system::XThread::kStackAddressRangeBegin &&
                    stack_top < rex::system::XThread::kStackAddressRangeEnd) {
                    frame = tw2_real_fix::ThreadFrameBytes(stack_need);
                    ts->context()->r1.u64 -= frame;
                }
            }
        }
        if (resume_after) {
            if (thread) {
                uint32_t prev_suspend = 0;
                const uint32_t resume_status = thread->Resume(&prev_suspend);
                LOGI("[wait] thread 0x%08X id %u resumed via %s: status 0x%08X prev suspend %u now %u", handle,
                     tid, found_via, resume_status, prev_suspend, thread->suspend_count());
            } else {
                LOGI("[wait] thread 0x%08X: NO thread object for tid %u or handle (call %llu) -- forced-suspended "
                     "thread stranded, direct rewrite must stay off",
                     handle, tid, n);
            }
        }
    }
    LOGI("[wait] created thread handle 0x%08X id %u entry 0x%08X param 0x%08X status 0x%08X stack asked %u got "
         "%u frame %u stack top 0x%08X (call %llu)",
         handle, tid, entry, param, status, stack_request, stack_need, frame, stack_top, n);
}

extern "C" const char* TW2_LastWaitName() {
    const char* p = g_last_wait.load(std::memory_order_relaxed);
    return p ? p : "none";
}
extern "C" unsigned long long TW2_LastWaitCount() { return g_last_wait_count.load(std::memory_order_relaxed); }
extern "C" unsigned int TW2_LastWaitHandle() { return g_last_wait_handle.load(std::memory_order_relaxed); }
extern "C" long long TW2_LastWaitMs() { return g_last_wait_ms.load(std::memory_order_relaxed); }
extern "C" const char* TW2_LongestWaitName() {
    const char* p = g_longest_wait.load(std::memory_order_relaxed);
    return p ? p : "none";
}
extern "C" long long TW2_LongestWaitMs() { return g_longest_wait_ms.load(std::memory_order_relaxed); }

// tw2de (2026-12-12, v104): the critical-section path, observed and NOT changed.
//
// The guest enters renut's device-creation hook, calls InitializePresentationParameters (sub_82D1DC50), that
// function calls sub_82D1D978 which returns, and the very next instruction is a call to RtlLeaveCriticalSection at
// 0x82D1DC5C. After that the guest context never changes again and the host thread sits in libc at about a third of
// a core, which is lock contention rather than a compute loop. So the last thing the guest asked for is that leave,
// and whether the thread is still inside it is the question these wrappers answer.
//
// They forward to the SDK function unchanged: same arguments, same result, one extra call frame. The SDK's own
// critical-section body is not touched. Patching it before we can name the thread that holds the lock is exactly what
// we were told not to do, because a guessed unlock in a D3D init path corrupts state silently.
extern "C" int TW2_SelfTid();
extern "C" void __imp__RtlInitializeCriticalSection(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__RtlEnterCriticalSection(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__RtlLeaveCriticalSection(PPCContext& ctx, uint8_t* base);

namespace {

struct CsTrace {
    std::atomic<unsigned long long> init_calls{0};
    std::atomic<unsigned long long> enter_calls{0};
    std::atomic<unsigned long long> leave_calls{0};
    std::atomic<unsigned long long> leave_done{0};
    std::atomic<int> inside_leave{0};
    std::atomic<uint32_t> leave_cs{0};
    std::atomic<int> leave_tid{0};
    std::atomic<int32_t> leave_lock_count{0};
    std::atomic<int32_t> leave_recursion{0};
    std::atomic<uint32_t> leave_owner{0};
};

CsTrace g_cs_trace;

}  // namespace

extern "C" void Tw2OvrRtlInitializeCriticalSection(PPCContext& ctx, uint8_t* base) {
    const unsigned long long n = g_cs_trace.init_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4) {
        LOGI("[critsec] RtlInitializeCriticalSection call %llu cs=0x%08X tid=%d", n,
             static_cast<uint32_t>(ctx.r3.u64), TW2_SelfTid());
    }
    __imp__RtlInitializeCriticalSection(ctx, base);
}

extern "C" void Tw2OvrRtlEnterCriticalSection(PPCContext& ctx, uint8_t* base) {
    const unsigned long long n = g_cs_trace.enter_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4) {
        LOGI("[critsec] RtlEnterCriticalSection call %llu cs=0x%08X tid=%d", n, static_cast<uint32_t>(ctx.r3.u64),
             TW2_SelfTid());
    }
    __imp__RtlEnterCriticalSection(ctx, base);
}

namespace {

void ReadCsFields(uint8_t* base, uint32_t cs, int32_t& lock_count, int32_t& recursion, uint32_t& owner) {
    lock_count = 0;
    recursion = 0;
    owner = 0;
    if (base == nullptr || cs < 0x1000u) return;
    const uint8_t* p = base + cs;
    int32_t lc = 0;
    std::memcpy(&lc, p + 0x10, sizeof(lc));
    lock_count = lc;
    uint32_t be = 0;
    std::memcpy(&be, p + 0x14, sizeof(be));
    recursion = static_cast<int32_t>(__builtin_bswap32(be));
    std::memcpy(&be, p + 0x18, sizeof(be));
    owner = __builtin_bswap32(be);
}

}  // namespace

extern "C" void Tw2OvrRtlLeaveCriticalSection(PPCContext& ctx, uint8_t* base) {
    const unsigned long long n = g_cs_trace.leave_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t cs = static_cast<uint32_t>(ctx.r3.u64);
    int32_t lock_count = 0;
    int32_t recursion = 0;
    uint32_t owner = 0;
    ReadCsFields(base, cs, lock_count, recursion, owner);
    g_cs_trace.leave_cs.store(cs, std::memory_order_relaxed);
    g_cs_trace.leave_tid.store(TW2_SelfTid(), std::memory_order_relaxed);
    g_cs_trace.leave_lock_count.store(lock_count, std::memory_order_relaxed);
    g_cs_trace.leave_recursion.store(recursion, std::memory_order_relaxed);
    g_cs_trace.leave_owner.store(owner, std::memory_order_relaxed);
    g_cs_trace.inside_leave.store(1, std::memory_order_relaxed);
    if (n <= 4) {
        LOGI("[critsec] RtlLeaveCriticalSection call %llu cs=0x%08X tid=%d lock_count=%d recursion=%d owner=0x%08X "
             "-> %s",
             n, cs, TW2_SelfTid(), lock_count, recursion, owner,
             recursion > 1 ? "recursion path, no event"
                           : (lock_count - 1 != -1 ? "SIGNAL path, object-table lookup" : "last owner, no waiter"));
    }
    __imp__RtlLeaveCriticalSection(ctx, base);
    g_cs_trace.inside_leave.store(0, std::memory_order_relaxed);
    const unsigned long long done = g_cs_trace.leave_done.fetch_add(1, std::memory_order_relaxed) + 1;
    if (done <= 4) {
        LOGI("[critsec] RtlLeaveCriticalSection returned %llu tid=%d", done, TW2_SelfTid());
    }
}

extern "C" const char* TW2_CsHleReport() {
    static char line[240];
    std::snprintf(line, sizeof(line),
                  "critsec hle: init %llu, enter %llu, leave %llu (returned %llu) | inside leave now %s on cs 0x%08X "
                  "tid %d, lock_count %d, recursion %d, owner 0x%08X",
                  g_cs_trace.init_calls.load(std::memory_order_relaxed),
                  g_cs_trace.enter_calls.load(std::memory_order_relaxed),
                  g_cs_trace.leave_calls.load(std::memory_order_relaxed),
                  g_cs_trace.leave_done.load(std::memory_order_relaxed),
                  g_cs_trace.inside_leave.load(std::memory_order_relaxed) != 0 ? "YES" : "no",
                  g_cs_trace.leave_cs.load(std::memory_order_relaxed),
                  g_cs_trace.leave_tid.load(std::memory_order_relaxed),
                  g_cs_trace.leave_lock_count.load(std::memory_order_relaxed),
                  g_cs_trace.leave_recursion.load(std::memory_order_relaxed),
                  g_cs_trace.leave_owner.load(std::memory_order_relaxed));
    return line;
}

extern "C" int TW2_CsHleInsideLeaveTid() {
    if (g_cs_trace.inside_leave.load(std::memory_order_relaxed) == 0) return 0;
    return g_cs_trace.leave_tid.load(std::memory_order_relaxed);
}

// tw2de (2026-12-13): an import the port cannot honour must fail, not lie.
//
// The linked archive answers NetDll_getsockname with a stub that reports success and leaves
// the caller's name buffer untouched. A caller cannot tell that apart from a real answer, so
// it uses whatever was in the buffer: on the host harness the guest then loaded through a
// null pointer eight bytes in, and the fault named the instruction (lwz r5,8(r4) with
// r4 = 0xFFFFFFF8, i.e. null minus eight).
//
// The honest answer is the error a real socket layer gives when there is no socket. A caller
// is written to handle a failed query; almost none handle a success with garbage. This is
// behind TW2_HONEST_STUB_FAILURE so the previous behaviour is one flag away, and the same
// rule applies to any other import whose stub reports success without filling its outputs.
#ifndef TW2_HONEST_STUB_FAILURE
#define TW2_HONEST_STUB_FAILURE 1
#endif

// Winsock error returned when the descriptor is not a socket. The guest checks this value.
static constexpr uint32_t kTw2WsaNotSock = 10038u;

extern "C" void __imp__NetDll_getsockname(PPCContext& ctx, uint8_t* base);

extern "C" void Tw2OvrNetDll_getsockname(PPCContext& ctx, uint8_t* base) {
    static std::atomic<unsigned long long> calls{0};
    const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!TW2_HONEST_STUB_FAILURE) {
        __imp__NetDll_getsockname(ctx, base);
        if (n <= 8) LOGI("[net] NetDll_getsockname passed through to the SDK stub (call %llu)", n);
        return;
    }
    // Nothing in this port creates a socket, so there is no name to report and success would
    // be a lie. r3 carries the error the guest is written to handle.
    ctx.r3.u64 = kTw2WsaNotSock;
    if (n <= 8) {
        LOGI("[net] NetDll_getsockname: no socket layer, returning WSAENOTSOCK %u (call %llu)",
             kTw2WsaNotSock, n);
    }
}


// F37 (2026-12-25, build 572): async IO completion + guest pacing.
//
// NtReadFile/NtWriteFile (r3 handle, r4 event, r5 ApcRoutine,
// r6 ApcContext, r7 IoStatusBlock, r8 buffer, r9 length,
// r10 ByteOffset*): the status block is stamped STATUS_PENDING
// before the SDK call, so a guest polling the block can never read
// the previous request's success while this one is in flight. If
// the SDK returns a final result but leaves our pending stamp in
// the block, it completed the IO without completing the block --
// the streaming shape where the guest polls forever -- so the
// block is repaired (status + information) and the event signalled
// (tw2_real_fix::DecideIoCompletion; a second signal is harmless).
// When the SDK completes the block itself, nothing here changes
// behaviour. Slow calls (>=20 ms: FUSE on the game folder, the
// busiest wchan in 572's alive samples) are counted and logged
// capped, so the digest names the streaming cost.
extern "C" void TW2_PortLog(const char* msg);
extern "C" void __imp__NtSetEvent(PPCContext& ctx, uint8_t* base);
namespace {
std::atomic<unsigned long long> g_io_calls{0};
std::atomic<unsigned long long> g_io_slow{0};
std::atomic<unsigned long long> g_io_repaired{0};
std::atomic<unsigned long long> g_io_bytes{0};
std::atomic<unsigned long long> g_io_apc_calls{0};

void WriteGuestU32(uint8_t* base, uint32_t guest_addr, uint32_t value) {
    const uint32_t raw = __builtin_bswap32(value);
    std::memcpy(base + guest_addr, &raw, sizeof(raw));
}

template <typename Impl>
void Tw2IoPass(const char* name, PPCContext& ctx, uint8_t* base, Impl&& impl) {
    const uint32_t handle = static_cast<uint32_t>(ctx.r3.u64);  // 594: save pre-call; r3 is the NTSTATUS after
    const uint32_t event_handle = static_cast<uint32_t>(ctx.r4.u64);
    const uint32_t apc_routine = static_cast<uint32_t>(ctx.r5.u64);
    const uint32_t apc_context = static_cast<uint32_t>(ctx.r6.u64);
    const uint32_t io_status = static_cast<uint32_t>(ctx.r7.u64);
    const uint32_t length = static_cast<uint32_t>(ctx.r9.u64);
    const bool has_block = base != nullptr && io_status >= 0x1000u;
    if (has_block) {
        WriteGuestU32(base, io_status, tw2_real_fix::kStatusPending);
        WriteGuestU32(base, io_status + 4, 0);
    }
    const auto t0 = std::chrono::steady_clock::now();
    impl(ctx, base);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    const uint32_t result = static_cast<uint32_t>(ctx.r3.u64);
    const unsigned long long n = g_io_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    g_io_bytes.fetch_add(length, std::memory_order_relaxed);
    // F38: engagement proof. Before the direct-call rewrite this wrapper
    // never ran on device (direct bl compiles to __imp__NtReadFile), and
    // repair/slow lines alone cannot distinguish "healthy" from "absent".
    if (n == 1 || (n % 10000) == 0) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[io] %s wrapper engaged, call %llu, length %u, apc 0x%08X, "
                      "event 0x%08X, result 0x%08X",
                      name, n, length, apc_routine, event_handle, result);
        TW2_PortLog(line);
    }
    uint32_t block_status = 0;
    if (has_block) {
        block_status = ReadGuestU32(base, io_status);
        // tw2de (2026-12-25, 595): the transferred count, which nothing printed before. The open trace says whether a
        // file was there at all; this says what came back from it, so "present but empty" and "read at end of file"
        // stop looking the same. First 64 reads, then every five thousandth.
        {
            static std::atomic<unsigned long long> said{0};
            const unsigned long long k = said.fetch_add(1, std::memory_order_relaxed) + 1;
            if (k <= 64 || (k % 5000) == 0) {
                const uint32_t transferred = ReadGuestU32(base, io_status + 4);
                char line[200];
                std::snprintf(line, sizeof(line),
                              "[io] %s #%llu handle 0x%08X asked %u transferred %u status 0x%08X result 0x%08X",
                              name, k, handle, length, transferred, block_status,
                              result);
                TW2_PortLog(line);
            }
        }
        const auto decision = tw2_real_fix::DecideIoCompletion(
            result, block_status, length, event_handle != 0, true,
            apc_routine != 0);
        if (decision.repair_block) {
            WriteGuestU32(base, io_status, decision.status);
            WriteGuestU32(base, io_status + 4, decision.information);
            const unsigned long long repaired =
                g_io_repaired.fetch_add(1, std::memory_order_relaxed) + 1;
            if (decision.signal_event) {
                const uint64_t saved_r3 = ctx.r3.u64;
                const uint64_t saved_r4 = ctx.r4.u64;
                ctx.r3.u64 = event_handle;
                ctx.r4.u64 = 0;
                __imp__NtSetEvent(ctx, base);
                ctx.r3.u64 = saved_r3;
                ctx.r4.u64 = saved_r4;
            }
            if (repaired <= 16) {
                char line[224];
                std::snprintf(line, sizeof(line),
                              "[io] %s completion repaired #%llu: result 0x%08X, block was "
                              "still pending, length %u, apc 0x%08X%s, event 0x%08X",
                              name, repaired, result, length, apc_routine,
                              decision.apc_unqueued ? " (APC not queued by repair)" : "",
                              event_handle);
                TW2_PortLog(line);
            }
        }
    }
    // F39: every APC-bearing leg named, capped. Before, only the repair
    // leg logged, so "SDK completed the block but dropped the APC" and
    // "guest never uses APCs" were indistinguishable -- and the first
    // is an alertable-wait stall with a healthy-looking status block.
    if (apc_routine != 0) {
        const unsigned long long apc_n =
            g_io_apc_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (apc_n <= 16 || (apc_n % 1000) == 0) {
            const auto evidence = tw2_real_fix::ClassifyApcCompletion(
                result, block_status, true, has_block);
            char line[256];
            std::snprintf(line, sizeof(line),
                          "[io] %s APC-bearing #%llu (call %llu): apc 0x%08X ctx 0x%08X "
                          "event 0x%08X result 0x%08X block 0x%08X evidence %s",
                          name, apc_n, n, apc_routine, apc_context, event_handle, result,
                          block_status, tw2_real_fix::ApcEvidenceName(evidence));
            TW2_PortLog(line);
        }
    }
    if (tw2_real_fix::IsSlowIo(ms)) {
        const unsigned long long slow =
            g_io_slow.fetch_add(1, std::memory_order_relaxed) + 1;
        if (slow <= 32 || (slow % 100) == 0) {
            char line[224];
            std::snprintf(line, sizeof(line),
                          "[io] %s slow #%llu of %llu calls: %lld ms, length %u, result "
                          "0x%08X, apc 0x%08X (FUSE game folder)",
                          name, slow, n, ms, length, result, apc_routine);
            TW2_PortLog(line);
        }
    }
}
}  // namespace

extern "C" void __imp__NtReadFile(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrNtReadFile(PPCContext& ctx, uint8_t* base) {
    Tw2IoPass("NtReadFile", ctx, base,
              [](PPCContext& c, uint8_t* b) { __imp__NtReadFile(c, b); });
}

extern "C" void __imp__NtWriteFile(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrNtWriteFile(PPCContext& ctx, uint8_t* base) {
    Tw2IoPass("NtWriteFile", ctx, base,
              [](PPCContext& c, uint8_t* b) { __imp__NtWriteFile(c, b); });
}

// 590: the one file operation the port never saw. Reads are wrapped (Tw2IoPass above) and the stream builder
// sub_82F89570 prints one line per open, but neither says the NAME the guest asked for or the status the kernel gave
// back - so a run that stops after opening a config file cannot say whether the next open failed, returned an error,
// or was never issued at all. The 589 device run asked exactly that question about "Release.name" and the log could
// not answer it. These two wrappers print the name and the status, capped, and an engagement line, so a run where
// they never appear is distinguishable from a run where every open succeeded.
namespace {
std::atomic<uint64_t> g_open_calls{0};
std::atomic<uint64_t> g_open_fail_said{0};

// 594: X_OBJECT_ATTRIBUTES.name_ptr is a PANSI_STRING on Xbox 360 (xio.h), not UNICODE: Length is a byte/char
// count over a char buffer. 593 decoded it as UTF-16BE, so every path printed at half length as all-'?'.
void Tw2PrintGuestName(const uint8_t* base, uint32_t object_attributes, char* out, size_t out_size) {
    out[0] = '\0';
    if (base == nullptr || object_attributes < 0x1000u)
        return;
    const uint32_t name_ptr = ReadGuestU32(base, object_attributes + 4);  // OBJECT_ATTRIBUTES.ObjectName
    if (name_ptr < 0x1000u)
        return;
    const uint32_t length = ReadGuestU32(base, name_ptr) >> 16;           // low half is MaximumLength
    const uint32_t buffer = ReadGuestU32(base, name_ptr + 4);
    if (buffer < 0x1000u || length == 0)
        return;
    const uint32_t units = length > 120u ? 120u : length;
    size_t o = 0;
    for (uint32_t i = 0; i < units && o + 1 < out_size; ++i) {
        const uint8_t unit = base[buffer + i];
        out[o++] = (unit >= 0x20 && unit < 0x7F) ? char(unit) : '?';
    }
    out[o] = '\0';
}

void Tw2OpenPass(const char* name, PPCContext& ctx, uint8_t* base,
                 void (*call)(PPCContext&, uint8_t*)) {
    const uint32_t handle_ptr = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t object_attributes = static_cast<uint32_t>(ctx.r5.u64);
    char path[140];
    Tw2PrintGuestName(base, object_attributes, path, sizeof(path));
    const uint64_t n = g_open_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    call(ctx, base);
    const uint32_t status = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t handle = (handle_ptr >= 0x1000u && base != nullptr) ? ReadGuestU32(base, handle_ptr) : 0u;
    // Engagement first, so "no open lines" can never be read as "no opens".
    if (n == 1) {
        char line[240];
        std::snprintf(line, sizeof(line),
                      "[io] %s wrapper engaged, first open '%s' status 0x%08X handle 0x%08X", name, path, status,
                      handle);
        TW2_PortLog(line);
    }
    const bool failed = status != 0;
    // First forty opens, every thousandth after that, and every failure up to a cap: a healthy run costs a few lines,
    // a run that fails every open costs a few hundred, and a run that opens ten thousand files does not flood.
    const bool log_it = (n <= 40) || (n % 1000) == 0 ||  // 595 (audit E): back to %1000, logging cost; failures still always log
                        (failed && g_open_fail_said.fetch_add(1, std::memory_order_relaxed) < 200);
    if (log_it) {
        char line[240];
        std::snprintf(line, sizeof(line), "[io] %s #%llu '%s' status 0x%08X handle 0x%08X%s", name,
                      static_cast<unsigned long long>(n), path, status, handle, failed ? "  <- FAILED" : "");
        TW2_PortLog(line);
    }
}
}  // namespace

extern "C" void __imp__NtCreateFile(PPCContext& ctx, uint8_t* base) __attribute__((weak));
extern "C" void Tw2OvrNtCreateFile(PPCContext& ctx, uint8_t* base) {
    if (__imp__NtCreateFile == nullptr)
        return;
    Tw2OpenPass("NtCreateFile", ctx, base, __imp__NtCreateFile);
}

extern "C" void __imp__NtOpenFile(PPCContext& ctx, uint8_t* base) __attribute__((weak));
extern "C" void Tw2OvrNtOpenFile(PPCContext& ctx, uint8_t* base) {
    if (__imp__NtOpenFile == nullptr)
        return;
    Tw2OpenPass("NtOpenFile", ctx, base, __imp__NtOpenFile);
}

// F39: scatter/gather parity. NtReadFileScatter/NtWriteFileGather
// (handle, event, ApcRoutine, ApcContext, IoStatusBlock, SegmentArray,
// Length, ByteOffset*) share NtReadFile's register layout -- only r8
// is a segment array instead of a flat buffer, and r9 is still the
// total length -- so the same Tw2IoPass stamp/repair/APC-evidence
// applies verbatim. Before F39 these bypassed completion repair
// entirely (not in OVERRIDES, so even the table pointed at the SDK):
// a streaming path using scatter reads would poll a pending block
// forever with zero [io] lines. OPTIONAL in the patch script: if the
// guest does not import them, the build log says so and nothing here
// is reached; the SDK archive carries both symbols (strings), so the
// strong reference links either way -- experiment CI proves that.
extern "C" void __imp__NtReadFileScatter(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrNtReadFileScatter(PPCContext& ctx, uint8_t* base) {
    Tw2IoPass("NtReadFileScatter", ctx, base,
              [](PPCContext& c, uint8_t* b) { __imp__NtReadFileScatter(c, b); });
}

extern "C" void __imp__NtWriteFileGather(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrNtWriteFileGather(PPCContext& ctx, uint8_t* base) {
    Tw2IoPass("NtWriteFileGather", ctx, base,
              [](PPCContext& c, uint8_t* b) { __imp__NtWriteFileGather(c, b); });
}

// F37: NtYieldExecution pacing. A guest thread yielding in a tight
// poll loop (>1000 yields in 10 ms) sleeps 100 us instead, handing
// the core to the IO/render threads it is waiting on; ordinary
// yields forward to the SDK unchanged.
extern "C" void __imp__NtYieldExecution(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2OvrNtYieldExecution(PPCContext& ctx, uint8_t* base) {
    Tw2XamCheckPending();  // F45: a polling guest yields; watch its overlapped block
    thread_local tw2_real_fix::YieldWindow window;
    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    if (tw2_real_fix::YieldShouldSleep(window, now_ms)) {
        std::this_thread::sleep_for(
            std::chrono::microseconds(tw2_real_fix::kYieldSleepUs));
        ctx.r3.u64 = 0;
        return;
    }
    __imp__NtYieldExecution(ctx, base);
}
