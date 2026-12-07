#include "xenos_gpu.h"
#include "xex_loader.h"
#include <atomic>
#include <android/log.h>
#include "tw2_log.h"

#define LOG_TAG "Witcher2Xenos"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

std::atomic<bool> g_rb_active{false};
std::atomic<uint32_t> g_rb_addr{0};
std::atomic<uint32_t> g_rb_size{0};
std::atomic<uint32_t> g_rb_read_ptr{0};
std::atomic<uint32_t> g_rb_write_ptr{0};
std::atomic<uint32_t> g_pm4_packets{0};
std::atomic<uint32_t> g_draw_calls{0};
std::atomic<uint32_t> g_vd_swaps{0};

inline uint32_t ReadGuestBE32(const uint8_t* base, uint32_t addr) {
    const uint8_t* p = base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

} // namespace

void XenosGpu::InitRingBuffer(uint32_t addr, uint32_t size_log2) {
    uint32_t size_bytes = (size_log2 < 28) ? (1u << (size_log2 + 3)) : (64u * 1024u);
    g_rb_addr.store(addr & 0x1FFFFFFFu);
    g_rb_size.store(size_bytes);
    g_rb_read_ptr.store(0);
    g_rb_write_ptr.store(0);
    g_rb_active.store(true);
    LOGI("Xenos RingBuffer Initialized: Addr=0x%08X Size=%u bytes", addr, size_bytes);
}

void XenosGpu::SubmitRingBufferWritePtr(uint32_t write_ptr) {
    g_rb_write_ptr.store(write_ptr);
    ProcessPendingCommands();
}

void XenosGpu::ProcessPendingCommands() {
    if (!g_rb_active.load()) return;
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    uint32_t rb_addr = g_rb_addr.load();
    uint32_t rb_size = g_rb_size.load();
    if (!base || rb_addr == 0 || rb_size == 0) return;

    uint32_t rptr = g_rb_read_ptr.load();
    uint32_t wptr = g_rb_write_ptr.load();
    uint32_t max_dwords = rb_size / 4;

    uint32_t safety = 0;
    while (rptr != wptr && safety < 4096) {
        uint32_t pkt = ReadGuestBE32(base, rb_addr + (rptr % max_dwords) * 4);
        uint32_t pkt_type = (pkt >> 30) & 0x3;
        uint32_t count = ((pkt >> 16) & 0x3FFF) + 1;

        if (pkt_type == 3) {
            uint32_t opcode = (pkt >> 8) & 0x7F;
            // PM4_DRAW_INDX (0x22) أو PM4_DRAW_INDX_2 (0x36)
            if (opcode == 0x22 || opcode == 0x36) {
                g_draw_calls.fetch_add(1);
            }
            rptr = (rptr + count + 1) % max_dwords;
        } else if (pkt_type == 0) {
            rptr = (rptr + count + 1) % max_dwords;
        } else {
            rptr = (rptr + 1) % max_dwords;
        }
        g_pm4_packets.fetch_add(1);
        safety++;
    }
    g_rb_read_ptr.store(rptr);
}

void XenosGpu::NotifyVdSwap() {
    g_vd_swaps.fetch_add(1);
}

XenosGpuStats XenosGpu::GetStats() {
    XenosGpuStats st{};
    st.ringbuffer_active = g_rb_active.load();
    st.ringbuffer_addr = g_rb_addr.load();
    st.ringbuffer_size = g_rb_size.load();
    st.pm4_packets_processed = g_pm4_packets.load();
    st.draw_calls = g_draw_calls.load();
    st.vd_swaps = g_vd_swaps.load();
    return st;
}
