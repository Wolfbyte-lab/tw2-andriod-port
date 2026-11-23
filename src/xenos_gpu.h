#pragma once
#include <cstdint>

struct XenosGpuStats {
    bool ringbuffer_active;
    uint32_t ringbuffer_addr;
    uint32_t ringbuffer_size;
    uint32_t pm4_packets_processed;
    uint32_t draw_calls;
    uint32_t vd_swaps;
};

class XenosGpu {
public:
    static void InitRingBuffer(uint32_t addr, uint32_t size_log2);
    static void SubmitRingBufferWritePtr(uint32_t write_ptr);
    static void ProcessPendingCommands();
    static void NotifyVdSwap();
    static XenosGpuStats GetStats();
};

