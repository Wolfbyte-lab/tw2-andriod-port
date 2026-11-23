#pragma once
#include <cstdint>

struct alignas(16) PPCVector {
    float f[4];
};

struct PPCContext {
    uint64_t r[32];
    double f[32];
    PPCVector v[128];
    uint64_t lr;
    uint64_t ctr;
    uint32_t xer;
    uint32_t cr;
    uint32_t fpscr;
    uint32_t pc;
    uint32_t thread_id;
    uint32_t pcr_addr;
};

struct PpcRuntimeStats {
    bool running;
    uint32_t active_threads;
    uint64_t dispatched_calls;
    uint32_t last_pc;
    const char* stage_name;
};

class PpcRuntime {
public:
    static bool Initialize(uint8_t* guest_base, uint32_t entry_point);
    static void StartMainGuestThread();
    static void StopAllThreads();
    static PpcRuntimeStats GetStats();
};
