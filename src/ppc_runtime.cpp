#include "ppc_runtime.h"
#include "xenos_gpu.h"
#include <atomic>
#include <cstring>
#include <thread>
#include <unistd.h>
#include <android/log.h>

#define LOG_TAG "Witcher2PPC"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

using RecompFuncPtr = void (*)(PPCContext* ctx, uint8_t* base);

extern "C" RecompFuncPtr TW2_LookupRecompiledFunc(uint32_t guest_addr) __attribute__((weak));
extern "C" uint32_t TW2_GetMappedFunctionCount() __attribute__((weak));

namespace {

uint8_t* g_guest_mem = nullptr;
uint32_t g_entry_pc = 0x82880808;
std::atomic<bool> g_running{false};
std::atomic<uint32_t> g_thread_count{0};
std::atomic<uint64_t> g_dispatched_calls{0};
std::atomic<uint32_t> g_last_pc{0};
const char* g_stage = "IDLE";
std::thread g_main_worker;

inline void WriteGuestBE32(uint8_t* base, uint32_t addr, uint32_t val) {
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 24) & 0xFF);
    p[1] = uint8_t((val >> 16) & 0xFF);
    p[2] = uint8_t((val >> 8) & 0xFF);
    p[3] = uint8_t(val & 0xFF);
}

void GuestMainThreadEntry() {
    g_thread_count.fetch_add(1);
    PPCContext ctx{};
    std::memset(&ctx, 0, sizeof(ctx));

    // تهيئة مؤشر المكدس (r1) ومنطقة بيانات المعالج (r13 = PCR) داخل ذاكرة Xbox 360
    ctx.r[1] = 0x8E7F0000ULL;
    ctx.r[13] = 0x8F000000ULL;
    ctx.pc = g_entry_pc;
    ctx.thread_id = 1;
    ctx.pcr_addr = 0x8F000000u;

    if (g_guest_mem) {
        WriteGuestBE32(g_guest_mem, ctx.pcr_addr + 0x00, 0x8F001000u); // TLS pointer
        WriteGuestBE32(g_guest_mem, ctx.pcr_addr + 0x30, ctx.pcr_addr);
        WriteGuestBE32(g_guest_mem, ctx.pcr_addr + 0x100, ctx.thread_id);
    }

    LOGI("PPC Guest Thread Started at Entry=0x%08X | Stack=0x%08X", ctx.pc, uint32_t(ctx.r[1]));
    g_stage = "BOOTING_XEX";

    while (g_running.load()) {
        g_last_pc.store(ctx.pc);
        RecompFuncPtr fn = nullptr;
        if (TW2_LookupRecompiledFunc) {
            fn = TW2_LookupRecompiledFunc(ctx.pc);
        }

        if (fn && g_guest_mem) {
            g_stage = "EXEC_RECOMP";
            g_dispatched_calls.fetch_add(1);
            fn(&ctx, g_guest_mem);
            if (ctx.lr != 0 && ctx.lr != ctx.pc) {
                ctx.pc = uint32_t(ctx.lr);
            } else {
                usleep(1000);
            }
        } else {
            // إبقاء نبض حلقة النظام ومعالج Xenos نشطاً أثناء انتظار جدول الدوال الكامل
            g_stage = "VM_STANDBY";
            g_dispatched_calls.fetch_add(1);
            XenosGpu::ProcessPendingCommands();
            usleep(16000); // ~60Hz tick
        }
    }

    g_thread_count.fetch_sub(1);
}

} // namespace

bool PpcRuntime::Initialize(uint8_t* guest_base, uint32_t entry_point) {
    g_guest_mem = guest_base;
    if (entry_point != 0) {
        g_entry_pc = entry_point;
    }
    g_stage = "INITIALIZED";
    return g_guest_mem != nullptr;
}

void PpcRuntime::StartMainGuestThread() {
    if (g_running.exchange(true)) return;
    if (g_main_worker.joinable()) {
        g_main_worker.join();
    }
    g_main_worker = std::thread(GuestMainThreadEntry);
}

void PpcRuntime::StopAllThreads() {
    g_running.store(false);
    if (g_main_worker.joinable()) {
        g_main_worker.join();
    }
    g_stage = "STOPPED";
}

PpcRuntimeStats PpcRuntime::GetStats() {
    PpcRuntimeStats st{};
    st.running = g_running.load();
    st.active_threads = g_thread_count.load();
    st.dispatched_calls = g_dispatched_calls.load();
    st.last_pc = g_last_pc.load();
    st.stage_name = g_stage;
    return st;
}
