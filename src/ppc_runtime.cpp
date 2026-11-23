#include "ppc_runtime.h"
#include "xenos_gpu.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <android/log.h>

#define LOG_TAG "Witcher2PPC"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

using RecompFuncPtr = void (*)(PPCContext* ctx, uint8_t* base);

extern "C" RecompFuncPtr TW2_LookupRecompiledFunc(uint32_t guest_addr) __attribute__((weak));
extern "C" bool TW2_IsKnownFunctionAddress(uint32_t guest_addr) __attribute__((weak));
extern "C" uint32_t HLE_DispatchKernelSyscall(uint32_t ordinal, uint64_t* gpr, uint8_t* base) __attribute__((weak));
extern "C" void HLE_NotifyGpuMmioWrite(uint32_t addr, uint32_t val, uint8_t* base) __attribute__((weak));
extern "C" uint32_t HLE_ResolveXex2Imports(uint8_t* base) __attribute__((weak));

namespace {

uint8_t* g_base = nullptr;
uint32_t g_entry_point = 0x82880808;
std::atomic<bool> g_running{false};
std::atomic<uint64_t> g_dispatched_calls{0};
char g_stage_buf[64] = "INIT";

template <typename CtxT>
inline void SyncRegsToCtx(CtxT& ctx, const uint64_t (&regs)[32], uint32_t lr_val) {
    if constexpr (requires { ctx.r[0]; }) {
        std::memcpy(ctx.r, regs, sizeof(regs));
    } else if constexpr (requires { ctx.gpr[0]; }) {
        std::memcpy(ctx.gpr, regs, sizeof(regs));
    } else if constexpr (requires { ctx.regs[0]; }) {
        std::memcpy(ctx.regs, regs, sizeof(regs));
    }
    if constexpr (requires { ctx.lr; }) {
        ctx.lr = lr_val;
    }
}

template <typename CtxT>
inline void SyncRegsFromCtx(const CtxT& ctx, uint64_t (&regs)[32], uint32_t& lr_val) {
    if constexpr (requires { ctx.r[0]; }) {
        std::memcpy(regs, ctx.r, sizeof(regs));
    } else if constexpr (requires { ctx.gpr[0]; }) {
        std::memcpy(regs, ctx.gpr, sizeof(regs));
    } else if constexpr (requires { ctx.regs[0]; }) {
        std::memcpy(regs, ctx.regs, sizeof(regs));
    }
    if constexpr (requires { ctx.lr; }) {
        lr_val = static_cast<uint32_t>(ctx.lr);
    }
}

inline uint64_t GetXenonTimeBase() {
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    auto ns = duration_cast<nanoseconds>(steady_clock::now() - t0).count();
    return static_cast<uint64_t>(ns / 20) + 0x100000ULL;
}

inline bool IsValidGuestAddr(uint32_t addr) {
    return (addr < 0x90000000u) || (addr >= 0xA0000000u && addr < 0xE0000000u);
}

inline uint32_t LoadBE32(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint32_t LoadLE32(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t LoadBE64(uint32_t addr) {
    return (uint64_t(LoadBE32(addr)) << 32) | uint64_t(LoadBE32(addr + 4));
}

inline uint16_t LoadBE16(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

inline uint16_t LoadLE16(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline uint8_t LoadBE8(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    return g_base[addr];
}

inline void CheckGpuMmio(uint32_t addr, uint32_t val) {
    if ((addr & 0xFFFF0000u) == 0x7FC80000u || (addr & 0xFFFF0000u) == 0xEC800000u) {
        if (HLE_NotifyGpuMmioWrite) {
            HLE_NotifyGpuMmioWrite(addr, val, g_base);
        }
    }
}

inline void StoreBE32(uint32_t addr, uint32_t val) {
    CheckGpuMmio(addr, val);
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t((val >> 24) & 0xFF);
    p[1] = uint8_t((val >> 16) & 0xFF);
    p[2] = uint8_t((val >> 8) & 0xFF);
    p[3] = uint8_t(val & 0xFF);
}

inline void StoreLE32(uint32_t addr, uint32_t val) {
    CheckGpuMmio(addr, val);
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t(val & 0xFF);
    p[1] = uint8_t((val >> 8) & 0xFF);
    p[2] = uint8_t((val >> 16) & 0xFF);
    p[3] = uint8_t((val >> 24) & 0xFF);
}

inline void StoreBE64(uint32_t addr, uint64_t val) {
    StoreBE32(addr, uint32_t(val >> 32));
    StoreBE32(addr + 4, uint32_t(val & 0xFFFFFFFFu));
}

inline void StoreBE16(uint32_t addr, uint16_t val) {
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t((val >> 8) & 0xFF);
    p[1] = uint8_t(val & 0xFF);
}

inline void StoreLE16(uint32_t addr, uint16_t val) {
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t(val & 0xFF);
    p[1] = uint8_t((val >> 8) & 0xFF);
}

inline void StoreBE8(uint32_t addr, uint8_t val) {
    if (!g_base || !IsValidGuestAddr(addr)) return;
    g_base[addr] = val;
}

inline uint32_t Rotl32(uint32_t x, uint32_t n) {
    n &= 31u;
    return (n == 0) ? x : ((x << n) | (x >> (32u - n)));
}

inline uint64_t Rotl64(uint64_t x, uint32_t n) {
    n &= 63u;
    return (n == 0) ? x : ((x << n) | (x >> (64u - n)));
}

inline uint32_t BuildMask32(uint32_t mb, uint32_t me) {
    uint32_t m1 = 0xFFFFFFFFu >> mb;
    uint32_t m2 = 0xFFFFFFFFu << (31u - me);
    return (mb <= me) ? (m1 & m2) : (m1 | m2);
}

void UpdateCR0(uint32_t& cr, int32_t val, uint32_t xer) {
    uint32_t field = 0;
    if (val < 0) field |= 0x8;
    else if (val > 0) field |= 0x4;
    else field |= 0x2;
    if (xer & 0x80000000u) field |= 0x1;
    cr = (cr & 0x0FFFFFFFu) | (field << 28);
}

void SetCRFieldSigned(uint32_t& cr, uint32_t bf, int64_t a, int64_t b, uint32_t xer) {
    uint32_t field = 0;
    if (a < b) field |= 0x8;
    else if (a > b) field |= 0x4;
    else field |= 0x2;
    if (xer & 0x80000000u) field |= 0x1;
    uint32_t shift = (7u - (bf & 7u)) * 4u;
    cr = (cr & ~(0xFu << shift)) | (field << shift);
}

void SetCRFieldUnsigned(uint32_t& cr, uint32_t bf, uint64_t a, uint64_t b, uint32_t xer) {
    uint32_t field = 0;
    if (a < b) field |= 0x8;
    else if (a > b) field |= 0x4;
    else field |= 0x2;
    if (xer & 0x80000000u) field |= 0x1;
    uint32_t shift = (7u - (bf & 7u)) * 4u;
    cr = (cr & ~(0xFu << shift)) | (field << shift);
}

void SetCRFieldFloat(uint32_t& cr, uint32_t bf, double a, double b) {
    uint32_t field = 0;
    if (std::isnan(a) || std::isnan(b)) field = 0x1;
    else if (a < b) field = 0x8;
    else if (a > b) field = 0x4;
    else field = 0x2;
    uint32_t shift = (7u - (bf & 7u)) * 4u;
    cr = (cr & ~(0xFu << shift)) | (field << shift);
}

uint32_t HandleGuestSyscallOrImport(uint32_t target, uint64_t* r, uint32_t& next_heap) {
    g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
    if (HLE_DispatchKernelSyscall) {
        return HLE_DispatchKernelSyscall(target, r, g_base);
    }
    r[3] = 0;
    return 0;
}

void GuestMainThreadEntry() {
    uint32_t resolved_imps = 0;
    if (HLE_ResolveXex2Imports) {
        resolved_imps = HLE_ResolveXex2Imports(g_base);
    }
    std::snprintf(g_stage_buf, sizeof(g_stage_buf), "IMP:%u|BOOT", resolved_imps);
    LOGI("Starting PowerPC Xenon execution thread at entry 0x%08X (Resolved Imports=%u)", g_entry_point, resolved_imps);

    PPCContext ctx{};
    std::memset(&ctx, 0, sizeof(ctx));

    uint64_t r[32] = {0};
    double f[32] = {0.0};
    alignas(16) uint8_t v[128][16] = {{0}};
    uint32_t cr = 0;
    uint32_t xer = 0;
    uint32_t ctr = 0;
    uint32_t lr = 0x82000000u;
    uint32_t pc = g_entry_point;
    uint32_t last_ord = 0;
    uint32_t last_lib = 0;

    r[1] = 0x8E7F0000ULL;
    r[13] = 0x8F000000ULL;
    uint32_t heap_cursor = 0x88000000u;

    if (g_base) {
        StoreBE32(0x8F000000u, 0x8F001000u);
        StoreBE32(0x8F000100u, 0x00000001u);
    }

    while (g_running.load(std::memory_order_relaxed)) {
        for (int burst = 0; burst < 16384; ++burst) {
            if (TW2_LookupRecompiledFunc) {
                RecompFuncPtr fn = TW2_LookupRecompiledFunc(pc);
                if (fn) {
                    SyncRegsToCtx(ctx, r, lr);
                    fn(&ctx, g_base);
                    SyncRegsFromCtx(ctx, r, lr);
                    pc = lr;
                    g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }

            if (pc < 0x82000000u || pc >= 0x84000000u) {
                if (pc != 0) {
                    last_lib = (pc >> 16) & 0xFFu;
                    last_ord = pc & 0xFFFFu;
                    HandleGuestSyscallOrImport(pc, r, heap_cursor);
                } else {
                    r[3] = 0;
                }
                pc = lr;
                if (pc < 0x82000000u || pc >= 0x84000000u) {
                    pc = g_entry_point;
                }
                continue;
            }

            uint32_t inst = LoadBE32(pc);
            if (inst == 0) {
                pc += 4;
                continue;
            }

            uint32_t op = (inst >> 26) & 0x3Fu;
            uint32_t rd = (inst >> 21) & 0x1Fu;
            uint32_t ra = (inst >> 16) & 0x1Fu;
            uint32_t rb = (inst >> 11) & 0x1Fu;
            int16_t simm = static_cast<int16_t>(inst & 0xFFFFu);
            uint16_t uimm = static_cast<uint16_t>(inst & 0xFFFFu);
            uint32_t next_pc = pc + 4;

            switch (op) {
                case 4: {
                    uint32_t vxop = inst & 0x7FFu;
                    uint32_t vd = rd | ((inst & 1u) << 5);
                    uint32_t va = ra | ((inst & 0x20u) << 0);
                    uint32_t vb = rb | ((inst & 0x40u) >> 1);
                    if (vxop == 1220) {
                        for (int i = 0; i < 16; ++i) v[vd][i] = v[va][i] ^ v[vb][i];
                    } else if (vxop == 1156) {
                        for (int i = 0; i < 16; ++i) v[vd][i] = v[va][i] | v[vb][i];
                    } else if (vxop == 1028) {
                        for (int i = 0; i < 16; ++i) v[vd][i] = v[va][i] & v[vb][i];
                    } else if (vxop == 908 || vxop == 780) {
                        int8_t imm5 = int8_t((ra & 0x1Fu) << 3) >> 3;
                        std::memset(v[vd], uint8_t(imm5), 16);
                    }
                    break;
                }
                case 7:
                    r[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r[ra])) * simm);
                    break;
                case 8: {
                    uint64_t res = static_cast<uint64_t>(static_cast<int64_t>(simm)) - (r[ra] & 0xFFFFFFFFu);
                    r[rd] = res;
                    break;
                }
                case 10: {
                    uint32_t bf = (rd >> 2) & 7u;
                    bool l = (rd & 1u) != 0;
                    if (l) SetCRFieldUnsigned(cr, bf, r[ra], uimm, xer);
                    else SetCRFieldUnsigned(cr, bf, uint32_t(r[ra]), uimm, xer);
                    break;
                }
                case 11: {
                    uint32_t bf = (rd >> 2) & 7u;
                    bool l = (rd & 1u) != 0;
                    if (l) SetCRFieldSigned(cr, bf, int64_t(r[ra]), simm, xer);
                    else SetCRFieldSigned(cr, bf, int32_t(r[ra]), simm, xer);
                    break;
                }
                case 12:
                case 13: {
                    uint32_t res = uint32_t(r[ra]) + uint32_t(int32_t(simm));
                    r[rd] = static_cast<uint64_t>(int64_t(int32_t(res)));
                    if (op == 13) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 14:
                    r[rd] = (ra == 0) ? uint64_t(int64_t(simm)) : (r[ra] + uint64_t(int64_t(simm)));
                    break;
                case 15: {
                    int64_t shifted = int64_t(simm) << 16;
                    r[rd] = (ra == 0) ? uint64_t(shifted) : (r[ra] + uint64_t(shifted));
                    break;
                }
                case 16: {
                    uint32_t bo = rd;
                    uint32_t bi = ra;
                    int32_t bd = int16_t(inst & 0xFFFCu);
                    bool aa = (inst & 2u) != 0;
                    bool lk = (inst & 1u) != 0;
                    if (lk) lr = pc + 4;
                    bool ctr_ok = true;
                    if ((bo & 4u) == 0) {
                        ctr -= 1;
                        ctr_ok = ((bo & 2u) != 0) ? (ctr == 0) : (ctr != 0);
                    }
                    bool cond_ok = true;
                    if ((bo & 16u) == 0) {
                        uint32_t bit = (cr >> (31u - bi)) & 1u;
                        uint32_t expected = (bo >> 3) & 1u;
                        cond_ok = (bit == expected);
                    }
                    if (ctr_ok && cond_ok) {
                        next_pc = aa ? uint32_t(bd) : (pc + uint32_t(bd));
                    }
                    break;
                }
                case 18: {
                    int32_t li = int32_t((inst & 0x03FFFFFCu) << 6) >> 6;
                    bool aa = (inst & 2u) != 0;
                    bool lk = (inst & 1u) != 0;
                    if (lk) {
                        lr = pc + 4;
                        g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
                    }
                    next_pc = aa ? uint32_t(li) : (pc + uint32_t(li));
                    break;
                }
                case 19: {
                    uint32_t xop = (inst >> 1) & 0x3FFu;
                    bool lk = (inst & 1u) != 0;
                    if (xop == 16) {
                        uint32_t bo = rd;
                        uint32_t bi = ra;
                        uint32_t target = lr & ~3u;
                        if (lk) lr = pc + 4;
                        bool ctr_ok = true;
                        if ((bo & 4u) == 0) {
                            ctr -= 1;
                            ctr_ok = ((bo & 2u) != 0) ? (ctr == 0) : (ctr != 0);
                        }
                        bool cond_ok = true;
                        if ((bo & 16u) == 0) {
                            uint32_t bit = (cr >> (31u - bi)) & 1u;
                            uint32_t expected = (bo >> 3) & 1u;
                            cond_ok = (bit == expected);
                        }
                        if (ctr_ok && cond_ok) next_pc = target;
                    } else if (xop == 528) {
                        uint32_t bo = rd;
                        uint32_t bi = ra;
                        uint32_t target = ctr & ~3u;
                        if (lk) {
                            lr = pc + 4;
                            g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
                        }
                        bool cond_ok = true;
                        if ((bo & 16u) == 0) {
                            uint32_t bit = (cr >> (31u - bi)) & 1u;
                            uint32_t expected = (bo >> 3) & 1u;
                            cond_ok = (bit == expected);
                        }
                        if (cond_ok) next_pc = target;
                    } else {
                        uint32_t bita = (cr >> (31u - ra)) & 1u;
                        uint32_t bitb = (cr >> (31u - rb)) & 1u;
                        uint32_t resb = 0;
                        bool write_crb = true;
                        if (xop == 33) resb = ~(bita | bitb) & 1u;
                        else if (xop == 129) resb = bita & (~bitb & 1u);
                        else if (xop == 193) resb = bita ^ bitb;
                        else if (xop == 225) resb = ~(bita & bitb) & 1u;
                        else if (xop == 257) resb = bita & bitb;
                        else if (xop == 289) resb = ~(bita ^ bitb) & 1u;
                        else if (xop == 417) resb = bita | (~bitb & 1u);
                        else if (xop == 449) resb = bita | bitb;
                        else write_crb = false;
                        if (write_crb) {
                            uint32_t shift = 31u - rd;
                            cr = (cr & ~(1u << shift)) | (resb << shift);
                        }
                    }
                    break;
                }
                case 20: {
                    uint32_t sh = rb;
                    uint32_t mb = (inst >> 6) & 0x1Fu;
                    uint32_t me = (inst >> 1) & 0x1Fu;
                    uint32_t rot = Rotl32(uint32_t(r[rd]), sh);
                    uint32_t mask = BuildMask32(mb, me);
                    uint32_t res = (rot & mask) | (uint32_t(r[ra]) & ~mask);
                    r[ra] = res;
                    if (inst & 1u) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 21: {
                    uint32_t sh = rb;
                    uint32_t mb = (inst >> 6) & 0x1Fu;
                    uint32_t me = (inst >> 1) & 0x1Fu;
                    uint32_t res = Rotl32(uint32_t(r[rd]), sh) & BuildMask32(mb, me);
                    r[ra] = res;
                    if (inst & 1u) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 23: {
                    uint32_t sh = uint32_t(r[rb]) & 0x1Fu;
                    uint32_t mb = (inst >> 6) & 0x1Fu;
                    uint32_t me = (inst >> 1) & 0x1Fu;
                    uint32_t res = Rotl32(uint32_t(r[rd]), sh) & BuildMask32(mb, me);
                    r[ra] = res;
                    if (inst & 1u) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 24:
                    r[ra] = r[rd] | uint64_t(uimm);
                    break;
                case 25:
                    r[ra] = r[rd] | (uint64_t(uimm) << 16);
                    break;
                case 26:
                    r[ra] = r[rd] ^ uint64_t(uimm);
                    break;
                case 27:
                    r[ra] = r[rd] ^ (uint64_t(uimm) << 16);
                    break;
                case 28: {
                    uint64_t res = r[rd] & uint64_t(uimm);
                    r[ra] = res;
                    UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 29: {
                    uint64_t res = r[rd] & (uint64_t(uimm) << 16);
                    r[ra] = res;
                    UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 30: {
                    uint32_t sh = ((inst >> 11) & 0x1Fu) | ((inst & 2u) << 4);
                    uint32_t mb = ((inst >> 6) & 0x1Fu) | (inst & 0x20u);
                    uint32_t sub = (inst >> 2) & 7u;
                    uint64_t rot = Rotl64(r[rd], sh);
                    if (sub == 0) {
                        uint64_t mask = (~0ULL) >> mb;
                        r[ra] = rot & mask;
                    } else if (sub == 1) {
                        uint64_t mask = (~0ULL) << (63u - mb);
                        r[ra] = rot & mask;
                    } else {
                        r[ra] = rot;
                    }
                    if (inst & 1u) UpdateCR0(cr, int32_t(r[ra]), xer);
                    break;
                }
                case 31: {
                    uint32_t xop = (inst >> 1) & 0x3FFu;
                    bool rc = (inst & 1u) != 0;
                    switch (xop) {
                        case 0: {
                            uint32_t bf = (rd >> 2) & 7u;
                            bool l = (rd & 1u) != 0;
                            if (l) SetCRFieldSigned(cr, bf, int64_t(r[ra]), int64_t(r[rb]), xer);
                            else SetCRFieldSigned(cr, bf, int32_t(r[ra]), int32_t(r[rb]), xer);
                            break;
                        }
                        case 32: {
                            uint32_t bf = (rd >> 2) & 7u;
                            bool l = (rd & 1u) != 0;
                            if (l) SetCRFieldUnsigned(cr, bf, r[ra], r[rb], xer);
                            else SetCRFieldUnsigned(cr, bf, uint32_t(r[ra]), uint32_t(r[rb]), xer);
                            break;
                        }
                        case 8:
                        case 40:
                        case 136:
                            r[rd] = r[rb] - r[ra];
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 10:
                        case 138:
                        case 266:
                            r[rd] = r[ra] + r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 202:
                            r[rd] = r[ra];
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 104:
                            r[rd] = uint64_t(-int64_t(r[ra]));
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 235:
                            r[rd] = uint64_t(int64_t(int32_t(r[ra])) * int64_t(int32_t(r[rb])));
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 233:
                            r[rd] = uint64_t(int64_t(r[ra]) * int64_t(r[rb]));
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 459:
                            r[rd] = (uint32_t(r[rb]) != 0) ? (uint32_t(r[ra]) / uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 491:
                            r[rd] = (int32_t(r[rb]) != 0) ? uint32_t(int32_t(r[ra]) / int32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 28:
                            r[ra] = r[rd] & r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 60:
                            r[ra] = r[rd] & ~r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 444:
                            r[ra] = r[rd] | r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 412:
                            r[ra] = r[rd] | ~r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 316:
                            r[ra] = r[rd] ^ r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 124:
                            r[ra] = ~(r[rd] | r[rb]);
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 24:
                            r[ra] = (uint32_t(r[rb]) < 32u) ? (uint32_t(r[rd]) << uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 27:
                            r[ra] = (uint32_t(r[rb]) < 64u) ? (r[rd] << uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 536:
                            r[ra] = (uint32_t(r[rb]) < 32u) ? (uint32_t(r[rd]) >> uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 539:
                            r[ra] = (uint32_t(r[rb]) < 64u) ? (r[rd] >> uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 792:
                            r[ra] = uint64_t(int64_t(int32_t(r[rd]) >> (uint32_t(r[rb]) & 31u)));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 824:
                            r[ra] = uint64_t(int64_t(int32_t(r[rd]) >> rb));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 954:
                            r[ra] = uint64_t(int64_t(int8_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 922:
                            r[ra] = uint64_t(int64_t(int16_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 986:
                            r[ra] = uint64_t(int64_t(int32_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 26:
                            r[ra] = (uint32_t(r[rd]) == 0) ? 32u : uint32_t(__builtin_clz(uint32_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 58:
                            r[ra] = (r[rd] == 0) ? 64u : uint32_t(__builtin_clzll(r[rd]));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 19:
                            r[rd] = cr;
                            break;
                        case 144:
                            cr = uint32_t(r[rd]);
                            break;
                        case 371: {
                            uint32_t tbr = ((rb & 0x1Fu) << 5) | (ra & 0x1Fu);
                            uint64_t tb = GetXenonTimeBase();
                            r[rd] = (tbr == 269) ? (tb >> 32) : tb;
                            break;
                        }
                        case 339: {
                            uint32_t spr = ((rb & 0x1Fu) << 5) | (ra & 0x1Fu);
                            if (spr == 8) r[rd] = lr;
                            else if (spr == 9) r[rd] = ctr;
                            else if (spr == 1) r[rd] = xer;
                            else if (spr == 268) r[rd] = GetXenonTimeBase();
                            else if (spr == 269) r[rd] = GetXenonTimeBase() >> 32;
                            break;
                        }
                        case 467: {
                            uint32_t spr = ((rb & 0x1Fu) << 5) | (ra & 0x1Fu);
                            if (spr == 8) lr = uint32_t(r[rd]);
                            else if (spr == 9) ctr = uint32_t(r[rd]);
                            else if (spr == 1) xer = uint32_t(r[rd]);
                            break;
                        }
                        case 23:
                        case 55: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadBE32(ea);
                            if (xop == 55 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 534: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadLE32(ea);
                            break;
                        }
                        case 87:
                        case 119: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadBE8(ea);
                            if (xop == 119 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 279:
                        case 311: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadBE16(ea);
                            if (xop == 311 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 790: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadLE16(ea);
                            break;
                        }
                        case 151:
                        case 183: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreBE32(ea, uint32_t(r[rd]));
                            if (xop == 183 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 662: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreLE32(ea, uint32_t(r[rd]));
                            break;
                        }
                        case 215:
                        case 247: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreBE8(ea, uint8_t(r[rd]));
                            if (xop == 247 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 407:
                        case 439: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreBE16(ea, uint16_t(r[rd]));
                            if (xop == 439 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 918: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreLE16(ea, uint16_t(r[rd]));
                            break;
                        }
                        case 103:
                        case 359: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]) & ~15u;
                            if (g_base && IsValidGuestAddr(ea)) std::memcpy(v[rd], g_base + ea, 16);
                            break;
                        }
                        case 231:
                        case 487: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]) & ~15u;
                            if (g_base && IsValidGuestAddr(ea)) std::memcpy(g_base + ea, v[rd], 16);
                            break;
                        }
                        case 20:
                            r[rd] = LoadBE32(uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]));
                            break;
                        case 150:
                            StoreBE32(uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]), uint32_t(r[rd]));
                            cr = (cr & 0x0FFFFFFFu) | 0x20000000u;
                            break;
                        case 1014: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]) & ~31u;
                            if (g_base && IsValidGuestAddr(ea)) std::memset(g_base + ea, 0, 32);
                            break;
                        }
                        default:
                            break;
                    }
                    break;
                }
                case 32:
                case 33: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = LoadBE32(ea);
                    if (op == 33 && ra != 0) r[ra] = ea;
                    break;
                }
                case 34:
                case 35: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = LoadBE8(ea);
                    if (op == 35 && ra != 0) r[ra] = ea;
                    break;
                }
                case 36:
                case 37: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    StoreBE32(ea, uint32_t(r[rd]));
                    if (op == 37 && ra != 0) r[ra] = ea;
                    break;
                }
                case 38:
                case 39: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    StoreBE8(ea, uint8_t(r[rd]));
                    if (op == 39 && ra != 0) r[ra] = ea;
                    break;
                }
                case 40:
                case 41: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = LoadBE16(ea);
                    if (op == 41 && ra != 0) r[ra] = ea;
                    break;
                }
                case 42:
                case 43: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = uint64_t(int64_t(int16_t(LoadBE16(ea))));
                    if (op == 43 && ra != 0) r[ra] = ea;
                    break;
                }
                case 44:
                case 45: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    StoreBE16(ea, uint16_t(r[rd]));
                    if (op == 45 && ra != 0) r[ra] = ea;
                    break;
                }
                case 48:
                case 49: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    uint32_t bits = LoadBE32(ea);
                    float fv = 0.0f;
                    std::memcpy(&fv, &bits, sizeof(float));
                    f[rd] = double(fv);
                    if (op == 49 && ra != 0) r[ra] = ea;
                    break;
                }
                case 50:
                case 51: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    uint64_t bits = LoadBE64(ea);
                    std::memcpy(&f[rd], &bits, sizeof(double));
                    if (op == 51 && ra != 0) r[ra] = ea;
                    break;
                }
                case 52:
                case 53: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    float fv = float(f[rd]);
                    uint32_t bits = 0;
                    std::memcpy(&bits, &fv, sizeof(uint32_t));
                    StoreBE32(ea, bits);
                    if (op == 53 && ra != 0) r[ra] = ea;
                    break;
                }
                case 54:
                case 55: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    uint64_t bits = 0;
                    std::memcpy(&bits, &f[rd], sizeof(uint64_t));
                    StoreBE64(ea, bits);
                    if (op == 55 && ra != 0) r[ra] = ea;
                    break;
                }
                case 58: {
                    int16_t ds = int16_t(inst & 0xFFFCu);
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(ds));
                    uint32_t sub = inst & 3u;
                    if (sub == 2) r[rd] = uint64_t(int64_t(int32_t(LoadBE32(ea))));
                    else r[rd] = LoadBE64(ea);
                    if (sub == 1 && ra != 0) r[ra] = ea;
                    break;
                }
                case 59: {
                    uint32_t fxop = (inst >> 1) & 0x1Fu;
                    uint32_t rc_f = (inst >> 6) & 0x1Fu;
                    if (fxop == 18) f[rd] = double(float(f[ra] / f[rb]));
                    else if (fxop == 20) f[rd] = double(float(f[ra] - f[rb]));
                    else if (fxop == 21) f[rd] = double(float(f[ra] + f[rb]));
                    else if (fxop == 25) f[rd] = double(float(f[ra] * f[rc_f]));
                    break;
                }
                case 62: {
                    int16_t ds = int16_t(inst & 0xFFFCu);
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(ds));
                    StoreBE64(ea, r[rd]);
                    if ((inst & 3u) == 1 && ra != 0) r[ra] = ea;
                    break;
                }
                case 63: {
                    uint32_t fxop = (inst >> 1) & 0x3FFu;
                    uint32_t fxop5 = (inst >> 1) & 0x1Fu;
                    uint32_t rc_f = (inst >> 6) & 0x1Fu;
                    if (fxop == 0 || fxop == 32) {
                        SetCRFieldFloat(cr, (rd >> 2) & 7u, f[ra], f[rb]);
                    } else if (fxop == 12) {
                        f[rd] = double(float(f[rb]));
                    } else if (fxop == 14 || fxop == 15) {
                        int32_t iv = static_cast<int32_t>(f[rb]);
                        uint64_t bits = uint32_t(iv);
                        std::memcpy(&f[rd], &bits, sizeof(double));
                    } else if (fxop == 40) {
                        f[rd] = -f[rb];
                    } else if (fxop == 72) {
                        f[rd] = f[rb];
                    } else if (fxop == 264) {
                        f[rd] = std::fabs(f[rb]);
                    } else if (fxop5 == 18) {
                        f[rd] = f[ra] / f[rb];
                    } else if (fxop5 == 20) {
                        f[rd] = f[ra] - f[rb];
                    } else if (fxop5 == 21) {
                        f[rd] = f[ra] + f[rb];
                    } else if (fxop5 == 23) {
                        f[rd] = (f[ra] >= 0.0) ? f[rc_f] : f[rb];
                    } else if (fxop5 == 25) {
                        f[rd] = f[ra] * f[rc_f];
                    } else if (fxop5 == 28) {
                        f[rd] = (f[ra] * f[rc_f]) - f[rb];
                    } else if (fxop5 == 29) {
                        f[rd] = (f[ra] * f[rc_f]) + f[rb];
                    }
                    break;
                }
                default:
                    break;
            }

            pc = next_pc;
        }

        std::snprintf(g_stage_buf, sizeof(g_stage_buf), "I:%u|L%u:%04X", resolved_imps, last_lib, last_ord);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

} // namespace

bool PpcRuntime::Initialize(uint8_t* guest_base, uint32_t entry_point) {
    g_base = guest_base;
    g_entry_point = (entry_point != 0) ? entry_point : 0x82880808u;
    std::snprintf(g_stage_buf, sizeof(g_stage_buf), "READY");
    return g_base != nullptr;
}

void PpcRuntime::StartMainGuestThread() {
    if (!g_base || g_running.exchange(true)) return;
    std::thread(GuestMainThreadEntry).detach();
}

PpcRuntimeStats PpcRuntime::GetStats() {
    PpcRuntimeStats st{};
    st.stage_name = g_stage_buf;
    st.dispatched_calls = g_dispatched_calls.load(std::memory_order_relaxed);
    return st;
}
#include "ppc_runtime.h"
#include "xenos_gpu.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <android/log.h>

#define LOG_TAG "Witcher2PPC"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

using RecompFuncPtr = void (*)(PPCContext* ctx, uint8_t* base);

extern "C" RecompFuncPtr TW2_LookupRecompiledFunc(uint32_t guest_addr) __attribute__((weak));
extern "C" bool TW2_IsKnownFunctionAddress(uint32_t guest_addr) __attribute__((weak));
extern "C" uint32_t HLE_DispatchKernelSyscall(uint32_t ordinal, uint64_t* gpr, uint8_t* base) __attribute__((weak));
extern "C" void HLE_NotifyGpuMmioWrite(uint32_t addr, uint32_t val, uint8_t* base) __attribute__((weak));
extern "C" uint32_t HLE_ResolveXex2Imports(uint8_t* base) __attribute__((weak));

namespace {

uint8_t* g_base = nullptr;
uint32_t g_entry_point = 0x82880808;
std::atomic<bool> g_running{false};
std::atomic<uint64_t> g_dispatched_calls{0};
char g_stage_buf[64] = "INIT";

template <typename CtxT>
inline void SyncRegsToCtx(CtxT& ctx, const uint64_t (&regs)[32], uint32_t lr_val) {
    if constexpr (requires { ctx.r[0]; }) {
        std::memcpy(ctx.r, regs, sizeof(regs));
    } else if constexpr (requires { ctx.gpr[0]; }) {
        std::memcpy(ctx.gpr, regs, sizeof(regs));
    } else if constexpr (requires { ctx.regs[0]; }) {
        std::memcpy(ctx.regs, regs, sizeof(regs));
    }
    if constexpr (requires { ctx.lr; }) {
        ctx.lr = lr_val;
    }
}

template <typename CtxT>
inline void SyncRegsFromCtx(const CtxT& ctx, uint64_t (&regs)[32], uint32_t& lr_val) {
    if constexpr (requires { ctx.r[0]; }) {
        std::memcpy(regs, ctx.r, sizeof(regs));
    } else if constexpr (requires { ctx.gpr[0]; }) {
        std::memcpy(regs, ctx.gpr, sizeof(regs));
    } else if constexpr (requires { ctx.regs[0]; }) {
        std::memcpy(regs, ctx.regs, sizeof(regs));
    }
    if constexpr (requires { ctx.lr; }) {
        lr_val = static_cast<uint32_t>(ctx.lr);
    }
}

inline uint64_t GetXenonTimeBase() {
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    auto ns = duration_cast<nanoseconds>(steady_clock::now() - t0).count();
    return static_cast<uint64_t>(ns / 20) + 0x100000ULL;
}

inline bool IsValidGuestAddr(uint32_t addr) {
    return (addr < 0x90000000u) || (addr >= 0xA0000000u && addr < 0xE0000000u);
}

inline uint32_t LoadBE32(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint32_t LoadLE32(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t LoadBE64(uint32_t addr) {
    return (uint64_t(LoadBE32(addr)) << 32) | uint64_t(LoadBE32(addr + 4));
}

inline uint16_t LoadBE16(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

inline uint16_t LoadLE16(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    const uint8_t* p = g_base + addr;
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline uint8_t LoadBE8(uint32_t addr) {
    if (!g_base || !IsValidGuestAddr(addr)) return 0;
    return g_base[addr];
}

inline void CheckGpuMmio(uint32_t addr, uint32_t val) {
    if ((addr & 0xFFFF0000u) == 0x7FC80000u || (addr & 0xFFFF0000u) == 0xEC800000u) {
        if (HLE_NotifyGpuMmioWrite) {
            HLE_NotifyGpuMmioWrite(addr, val, g_base);
        }
    }
}

inline void StoreBE32(uint32_t addr, uint32_t val) {
    CheckGpuMmio(addr, val);
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t((val >> 24) & 0xFF);
    p[1] = uint8_t((val >> 16) & 0xFF);
    p[2] = uint8_t((val >> 8) & 0xFF);
    p[3] = uint8_t(val & 0xFF);
}

inline void StoreLE32(uint32_t addr, uint32_t val) {
    CheckGpuMmio(addr, val);
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t(val & 0xFF);
    p[1] = uint8_t((val >> 8) & 0xFF);
    p[2] = uint8_t((val >> 16) & 0xFF);
    p[3] = uint8_t((val >> 24) & 0xFF);
}

inline void StoreBE64(uint32_t addr, uint64_t val) {
    StoreBE32(addr, uint32_t(val >> 32));
    StoreBE32(addr + 4, uint32_t(val & 0xFFFFFFFFu));
}

inline void StoreBE16(uint32_t addr, uint16_t val) {
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t((val >> 8) & 0xFF);
    p[1] = uint8_t(val & 0xFF);
}

inline void StoreLE16(uint32_t addr, uint16_t val) {
    if (!g_base || !IsValidGuestAddr(addr)) return;
    uint8_t* p = g_base + addr;
    p[0] = uint8_t(val & 0xFF);
    p[1] = uint8_t((val >> 8) & 0xFF);
}

inline void StoreBE8(uint32_t addr, uint8_t val) {
    if (!g_base || !IsValidGuestAddr(addr)) return;
    g_base[addr] = val;
}

inline uint32_t Rotl32(uint32_t x, uint32_t n) {
    n &= 31u;
    return (n == 0) ? x : ((x << n) | (x >> (32u - n)));
}

inline uint64_t Rotl64(uint64_t x, uint32_t n) {
    n &= 63u;
    return (n == 0) ? x : ((x << n) | (x >> (64u - n)));
}

inline uint32_t BuildMask32(uint32_t mb, uint32_t me) {
    uint32_t m1 = 0xFFFFFFFFu >> mb;
    uint32_t m2 = 0xFFFFFFFFu << (31u - me);
    return (mb <= me) ? (m1 & m2) : (m1 | m2);
}

void UpdateCR0(uint32_t& cr, int32_t val, uint32_t xer) {
    uint32_t field = 0;
    if (val < 0) field |= 0x8;
    else if (val > 0) field |= 0x4;
    else field |= 0x2;
    if (xer & 0x80000000u) field |= 0x1;
    cr = (cr & 0x0FFFFFFFu) | (field << 28);
}

void SetCRFieldSigned(uint32_t& cr, uint32_t bf, int64_t a, int64_t b, uint32_t xer) {
    uint32_t field = 0;
    if (a < b) field |= 0x8;
    else if (a > b) field |= 0x4;
    else field |= 0x2;
    if (xer & 0x80000000u) field |= 0x1;
    uint32_t shift = (7u - (bf & 7u)) * 4u;
    cr = (cr & ~(0xFu << shift)) | (field << shift);
}

void SetCRFieldUnsigned(uint32_t& cr, uint32_t bf, uint64_t a, uint64_t b, uint32_t xer) {
    uint32_t field = 0;
    if (a < b) field |= 0x8;
    else if (a > b) field |= 0x4;
    else field |= 0x2;
    if (xer & 0x80000000u) field |= 0x1;
    uint32_t shift = (7u - (bf & 7u)) * 4u;
    cr = (cr & ~(0xFu << shift)) | (field << shift);
}

void SetCRFieldFloat(uint32_t& cr, uint32_t bf, double a, double b) {
    uint32_t field = 0;
    if (std::isnan(a) || std::isnan(b)) field = 0x1;
    else if (a < b) field = 0x8;
    else if (a > b) field = 0x4;
    else field = 0x2;
    uint32_t shift = (7u - (bf & 7u)) * 4u;
    cr = (cr & ~(0xFu << shift)) | (field << shift);
}

uint32_t HandleGuestSyscallOrImport(uint32_t target, uint64_t* r, uint32_t& next_heap) {
    g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
    if (HLE_DispatchKernelSyscall) {
        return HLE_DispatchKernelSyscall(target, r, g_base);
    }
    r[3] = 0;
    return 0;
}

void GuestMainThreadEntry() {
    uint32_t resolved_imps = 0;
    if (HLE_ResolveXex2Imports) {
        resolved_imps = HLE_ResolveXex2Imports(g_base);
    }
    std::snprintf(g_stage_buf, sizeof(g_stage_buf), "IMP:%u|BOOT", resolved_imps);
    LOGI("Starting PowerPC Xenon execution thread at entry 0x%08X (Resolved Imports=%u)", g_entry_point, resolved_imps);

    PPCContext ctx{};
    std::memset(&ctx, 0, sizeof(ctx));

    uint64_t r[32] = {0};
    double f[32] = {0.0};
    alignas(16) uint8_t v[128][16] = {{0}};
    uint32_t cr = 0;
    uint32_t xer = 0;
    uint32_t ctr = 0;
    uint32_t lr = 0x82000000u;
    uint32_t pc = g_entry_point;
    uint32_t last_ord = 0;
    uint32_t last_lib = 0;

    r[1] = 0x8E7F0000ULL;
    r[13] = 0x8F000000ULL;
    uint32_t heap_cursor = 0x88000000u;

    if (g_base) {
        StoreBE32(0x8F000000u, 0x8F001000u);
        StoreBE32(0x8F000100u, 0x00000001u);
    }

    while (g_running.load(std::memory_order_relaxed)) {
        for (int burst = 0; burst < 16384; ++burst) {
            if (TW2_LookupRecompiledFunc) {
                RecompFuncPtr fn = TW2_LookupRecompiledFunc(pc);
                if (fn) {
                    SyncRegsToCtx(ctx, r, lr);
                    fn(&ctx, g_base);
                    SyncRegsFromCtx(ctx, r, lr);
                    pc = lr;
                    g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }

            if (pc < 0x82000000u || pc >= 0x84000000u) {
                if (pc != 0) {
                    last_lib = (pc >> 16) & 0xFFu;
                    last_ord = pc & 0xFFFFu;
                    HandleGuestSyscallOrImport(pc, r, heap_cursor);
                } else {
                    r[3] = 0;
                }
                pc = lr;
                if (pc < 0x82000000u || pc >= 0x84000000u) {
                    pc = g_entry_point;
                }
                continue;
            }

            uint32_t inst = LoadBE32(pc);
            if (inst == 0) {
                pc += 4;
                continue;
            }

            uint32_t op = (inst >> 26) & 0x3Fu;
            uint32_t rd = (inst >> 21) & 0x1Fu;
            uint32_t ra = (inst >> 16) & 0x1Fu;
            uint32_t rb = (inst >> 11) & 0x1Fu;
            int16_t simm = static_cast<int16_t>(inst & 0xFFFFu);
            uint16_t uimm = static_cast<uint16_t>(inst & 0xFFFFu);
            uint32_t next_pc = pc + 4;

            switch (op) {
                case 4: {
                    uint32_t vxop = inst & 0x7FFu;
                    uint32_t vd = rd | ((inst & 1u) << 5);
                    uint32_t va = ra | ((inst & 0x20u) << 0);
                    uint32_t vb = rb | ((inst & 0x40u) >> 1);
                    if (vxop == 1220) {
                        for (int i = 0; i < 16; ++i) v[vd][i] = v[va][i] ^ v[vb][i];
                    } else if (vxop == 1156) {
                        for (int i = 0; i < 16; ++i) v[vd][i] = v[va][i] | v[vb][i];
                    } else if (vxop == 1028) {
                        for (int i = 0; i < 16; ++i) v[vd][i] = v[va][i] & v[vb][i];
                    } else if (vxop == 908 || vxop == 780) {
                        int8_t imm5 = int8_t((ra & 0x1Fu) << 3) >> 3;
                        std::memset(v[vd], uint8_t(imm5), 16);
                    }
                    break;
                }
                case 7:
                    r[rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r[ra])) * simm);
                    break;
                case 8: {
                    uint64_t res = static_cast<uint64_t>(static_cast<int64_t>(simm)) - (r[ra] & 0xFFFFFFFFu);
                    r[rd] = res;
                    break;
                }
                case 10: {
                    uint32_t bf = (rd >> 2) & 7u;
                    bool l = (rd & 1u) != 0;
                    if (l) SetCRFieldUnsigned(cr, bf, r[ra], uimm, xer);
                    else SetCRFieldUnsigned(cr, bf, uint32_t(r[ra]), uimm, xer);
                    break;
                }
                case 11: {
                    uint32_t bf = (rd >> 2) & 7u;
                    bool l = (rd & 1u) != 0;
                    if (l) SetCRFieldSigned(cr, bf, int64_t(r[ra]), simm, xer);
                    else SetCRFieldSigned(cr, bf, int32_t(r[ra]), simm, xer);
                    break;
                }
                case 12:
                case 13: {
                    uint32_t res = uint32_t(r[ra]) + uint32_t(int32_t(simm));
                    r[rd] = static_cast<uint64_t>(int64_t(int32_t(res)));
                    if (op == 13) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 14:
                    r[rd] = (ra == 0) ? uint64_t(int64_t(simm)) : (r[ra] + uint64_t(int64_t(simm)));
                    break;
                case 15: {
                    int64_t shifted = int64_t(simm) << 16;
                    r[rd] = (ra == 0) ? uint64_t(shifted) : (r[ra] + uint64_t(shifted));
                    break;
                }
                case 16: {
                    uint32_t bo = rd;
                    uint32_t bi = ra;
                    int32_t bd = int16_t(inst & 0xFFFCu);
                    bool aa = (inst & 2u) != 0;
                    bool lk = (inst & 1u) != 0;
                    if (lk) lr = pc + 4;
                    bool ctr_ok = true;
                    if ((bo & 4u) == 0) {
                        ctr -= 1;
                        ctr_ok = ((bo & 2u) != 0) ? (ctr == 0) : (ctr != 0);
                    }
                    bool cond_ok = true;
                    if ((bo & 16u) == 0) {
                        uint32_t bit = (cr >> (31u - bi)) & 1u;
                        uint32_t expected = (bo >> 3) & 1u;
                        cond_ok = (bit == expected);
                    }
                    if (ctr_ok && cond_ok) {
                        next_pc = aa ? uint32_t(bd) : (pc + uint32_t(bd));
                    }
                    break;
                }
                case 18: {
                    int32_t li = int32_t((inst & 0x03FFFFFCu) << 6) >> 6;
                    bool aa = (inst & 2u) != 0;
                    bool lk = (inst & 1u) != 0;
                    if (lk) {
                        lr = pc + 4;
                        g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
                    }
                    next_pc = aa ? uint32_t(li) : (pc + uint32_t(li));
                    break;
                }
                case 19: {
                    uint32_t xop = (inst >> 1) & 0x3FFu;
                    bool lk = (inst & 1u) != 0;
                    if (xop == 16) {
                        uint32_t bo = rd;
                        uint32_t bi = ra;
                        uint32_t target = lr & ~3u;
                        if (lk) lr = pc + 4;
                        bool ctr_ok = true;
                        if ((bo & 4u) == 0) {
                            ctr -= 1;
                            ctr_ok = ((bo & 2u) != 0) ? (ctr == 0) : (ctr != 0);
                        }
                        bool cond_ok = true;
                        if ((bo & 16u) == 0) {
                            uint32_t bit = (cr >> (31u - bi)) & 1u;
                            uint32_t expected = (bo >> 3) & 1u;
                            cond_ok = (bit == expected);
                        }
                        if (ctr_ok && cond_ok) next_pc = target;
                    } else if (xop == 528) {
                        uint32_t bo = rd;
                        uint32_t bi = ra;
                        uint32_t target = ctr & ~3u;
                        if (lk) {
                            lr = pc + 4;
                            g_dispatched_calls.fetch_add(1, std::memory_order_relaxed);
                        }
                        bool cond_ok = true;
                        if ((bo & 16u) == 0) {
                            uint32_t bit = (cr >> (31u - bi)) & 1u;
                            uint32_t expected = (bo >> 3) & 1u;
                            cond_ok = (bit == expected);
                        }
                        if (cond_ok) next_pc = target;
                    } else {
                        uint32_t bita = (cr >> (31u - ra)) & 1u;
                        uint32_t bitb = (cr >> (31u - rb)) & 1u;
                        uint32_t resb = 0;
                        bool write_crb = true;
                        if (xop == 33) resb = ~(bita | bitb) & 1u;
                        else if (xop == 129) resb = bita & (~bitb & 1u);
                        else if (xop == 193) resb = bita ^ bitb;
                        else if (xop == 225) resb = ~(bita & bitb) & 1u;
                        else if (xop == 257) resb = bita & bitb;
                        else if (xop == 289) resb = ~(bita ^ bitb) & 1u;
                        else if (xop == 417) resb = bita | (~bitb & 1u);
                        else if (xop == 449) resb = bita | bitb;
                        else write_crb = false;
                        if (write_crb) {
                            uint32_t shift = 31u - rd;
                            cr = (cr & ~(1u << shift)) | (resb << shift);
                        }
                    }
                    break;
                }
                case 20: {
                    uint32_t sh = rb;
                    uint32_t mb = (inst >> 6) & 0x1Fu;
                    uint32_t me = (inst >> 1) & 0x1Fu;
                    uint32_t rot = Rotl32(uint32_t(r[rd]), sh);
                    uint32_t mask = BuildMask32(mb, me);
                    uint32_t res = (rot & mask) | (uint32_t(r[ra]) & ~mask);
                    r[ra] = res;
                    if (inst & 1u) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 21: {
                    uint32_t sh = rb;
                    uint32_t mb = (inst >> 6) & 0x1Fu;
                    uint32_t me = (inst >> 1) & 0x1Fu;
                    uint32_t res = Rotl32(uint32_t(r[rd]), sh) & BuildMask32(mb, me);
                    r[ra] = res;
                    if (inst & 1u) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 23: {
                    uint32_t sh = uint32_t(r[rb]) & 0x1Fu;
                    uint32_t mb = (inst >> 6) & 0x1Fu;
                    uint32_t me = (inst >> 1) & 0x1Fu;
                    uint32_t res = Rotl32(uint32_t(r[rd]), sh) & BuildMask32(mb, me);
                    r[ra] = res;
                    if (inst & 1u) UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 24:
                    r[ra] = r[rd] | uint64_t(uimm);
                    break;
                case 25:
                    r[ra] = r[rd] | (uint64_t(uimm) << 16);
                    break;
                case 26:
                    r[ra] = r[rd] ^ uint64_t(uimm);
                    break;
                case 27:
                    r[ra] = r[rd] ^ (uint64_t(uimm) << 16);
                    break;
                case 28: {
                    uint64_t res = r[rd] & uint64_t(uimm);
                    r[ra] = res;
                    UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 29: {
                    uint64_t res = r[rd] & (uint64_t(uimm) << 16);
                    r[ra] = res;
                    UpdateCR0(cr, int32_t(res), xer);
                    break;
                }
                case 30: {
                    uint32_t sh = ((inst >> 11) & 0x1Fu) | ((inst & 2u) << 4);
                    uint32_t mb = ((inst >> 6) & 0x1Fu) | (inst & 0x20u);
                    uint32_t sub = (inst >> 2) & 7u;
                    uint64_t rot = Rotl64(r[rd], sh);
                    if (sub == 0) {
                        uint64_t mask = (~0ULL) >> mb;
                        r[ra] = rot & mask;
                    } else if (sub == 1) {
                        uint64_t mask = (~0ULL) << (63u - mb);
                        r[ra] = rot & mask;
                    } else {
                        r[ra] = rot;
                    }
                    if (inst & 1u) UpdateCR0(cr, int32_t(r[ra]), xer);
                    break;
                }
                case 31: {
                    uint32_t xop = (inst >> 1) & 0x3FFu;
                    bool rc = (inst & 1u) != 0;
                    switch (xop) {
                        case 0: {
                            uint32_t bf = (rd >> 2) & 7u;
                            bool l = (rd & 1u) != 0;
                            if (l) SetCRFieldSigned(cr, bf, int64_t(r[ra]), int64_t(r[rb]), xer);
                            else SetCRFieldSigned(cr, bf, int32_t(r[ra]), int32_t(r[rb]), xer);
                            break;
                        }
                        case 32: {
                            uint32_t bf = (rd >> 2) & 7u;
                            bool l = (rd & 1u) != 0;
                            if (l) SetCRFieldUnsigned(cr, bf, r[ra], r[rb], xer);
                            else SetCRFieldUnsigned(cr, bf, uint32_t(r[ra]), uint32_t(r[rb]), xer);
                            break;
                        }
                        case 8:
                        case 40:
                        case 136:
                            r[rd] = r[rb] - r[ra];
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 10:
                        case 138:
                        case 266:
                            r[rd] = r[ra] + r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 202:
                            r[rd] = r[ra];
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 104:
                            r[rd] = uint64_t(-int64_t(r[ra]));
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 235:
                            r[rd] = uint64_t(int64_t(int32_t(r[ra])) * int64_t(int32_t(r[rb])));
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 233:
                            r[rd] = uint64_t(int64_t(r[ra]) * int64_t(r[rb]));
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 459:
                            r[rd] = (uint32_t(r[rb]) != 0) ? (uint32_t(r[ra]) / uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 491:
                            r[rd] = (int32_t(r[rb]) != 0) ? uint32_t(int32_t(r[ra]) / int32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[rd]), xer);
                            break;
                        case 28:
                            r[ra] = r[rd] & r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 60:
                            r[ra] = r[rd] & ~r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 444:
                            r[ra] = r[rd] | r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 412:
                            r[ra] = r[rd] | ~r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 316:
                            r[ra] = r[rd] ^ r[rb];
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 124:
                            r[ra] = ~(r[rd] | r[rb]);
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 24:
                            r[ra] = (uint32_t(r[rb]) < 32u) ? (uint32_t(r[rd]) << uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 27:
                            r[ra] = (uint32_t(r[rb]) < 64u) ? (r[rd] << uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 536:
                            r[ra] = (uint32_t(r[rb]) < 32u) ? (uint32_t(r[rd]) >> uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 539:
                            r[ra] = (uint32_t(r[rb]) < 64u) ? (r[rd] >> uint32_t(r[rb])) : 0;
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 792:
                            r[ra] = uint64_t(int64_t(int32_t(r[rd]) >> (uint32_t(r[rb]) & 31u)));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 824:
                            r[ra] = uint64_t(int64_t(int32_t(r[rd]) >> rb));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 954:
                            r[ra] = uint64_t(int64_t(int8_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 922:
                            r[ra] = uint64_t(int64_t(int16_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 986:
                            r[ra] = uint64_t(int64_t(int32_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 26:
                            r[ra] = (uint32_t(r[rd]) == 0) ? 32u : uint32_t(__builtin_clz(uint32_t(r[rd])));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 58:
                            r[ra] = (r[rd] == 0) ? 64u : uint32_t(__builtin_clzll(r[rd]));
                            if (rc) UpdateCR0(cr, int32_t(r[ra]), xer);
                            break;
                        case 19:
                            r[rd] = cr;
                            break;
                        case 144:
                            cr = uint32_t(r[rd]);
                            break;
                        case 371: {
                            uint32_t tbr = ((rb & 0x1Fu) << 5) | (ra & 0x1Fu);
                            uint64_t tb = GetXenonTimeBase();
                            r[rd] = (tbr == 269) ? (tb >> 32) : tb;
                            break;
                        }
                        case 339: {
                            uint32_t spr = ((rb & 0x1Fu) << 5) | (ra & 0x1Fu);
                            if (spr == 8) r[rd] = lr;
                            else if (spr == 9) r[rd] = ctr;
                            else if (spr == 1) r[rd] = xer;
                            else if (spr == 268) r[rd] = GetXenonTimeBase();
                            else if (spr == 269) r[rd] = GetXenonTimeBase() >> 32;
                            break;
                        }
                        case 467: {
                            uint32_t spr = ((rb & 0x1Fu) << 5) | (ra & 0x1Fu);
                            if (spr == 8) lr = uint32_t(r[rd]);
                            else if (spr == 9) ctr = uint32_t(r[rd]);
                            else if (spr == 1) xer = uint32_t(r[rd]);
                            break;
                        }
                        case 23:
                        case 55: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadBE32(ea);
                            if (xop == 55 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 534: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadLE32(ea);
                            break;
                        }
                        case 87:
                        case 119: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadBE8(ea);
                            if (xop == 119 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 279:
                        case 311: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadBE16(ea);
                            if (xop == 311 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 790: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            r[rd] = LoadLE16(ea);
                            break;
                        }
                        case 151:
                        case 183: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreBE32(ea, uint32_t(r[rd]));
                            if (xop == 183 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 662: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreLE32(ea, uint32_t(r[rd]));
                            break;
                        }
                        case 215:
                        case 247: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreBE8(ea, uint8_t(r[rd]));
                            if (xop == 247 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 407:
                        case 439: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreBE16(ea, uint16_t(r[rd]));
                            if (xop == 439 && ra != 0) r[ra] = ea;
                            break;
                        }
                        case 918: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]);
                            StoreLE16(ea, uint16_t(r[rd]));
                            break;
                        }
                        case 103:
                        case 359: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]) & ~15u;
                            if (g_base && IsValidGuestAddr(ea)) std::memcpy(v[rd], g_base + ea, 16);
                            break;
                        }
                        case 231:
                        case 487: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]) & ~15u;
                            if (g_base && IsValidGuestAddr(ea)) std::memcpy(g_base + ea, v[rd], 16);
                            break;
                        }
                        case 20:
                            r[rd] = LoadBE32(uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]));
                            break;
                        case 150:
                            StoreBE32(uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]), uint32_t(r[rd]));
                            cr = (cr & 0x0FFFFFFFu) | 0x20000000u;
                            break;
                        case 1014: {
                            uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + r[rb]) & ~31u;
                            if (g_base && IsValidGuestAddr(ea)) std::memset(g_base + ea, 0, 32);
                            break;
                        }
                        default:
                            break;
                    }
                    break;
                }
                case 32:
                case 33: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = LoadBE32(ea);
                    if (op == 33 && ra != 0) r[ra] = ea;
                    break;
                }
                case 34:
                case 35: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = LoadBE8(ea);
                    if (op == 35 && ra != 0) r[ra] = ea;
                    break;
                }
                case 36:
                case 37: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    StoreBE32(ea, uint32_t(r[rd]));
                    if (op == 37 && ra != 0) r[ra] = ea;
                    break;
                }
                case 38:
                case 39: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    StoreBE8(ea, uint8_t(r[rd]));
                    if (op == 39 && ra != 0) r[ra] = ea;
                    break;
                }
                case 40:
                case 41: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = LoadBE16(ea);
                    if (op == 41 && ra != 0) r[ra] = ea;
                    break;
                }
                case 42:
                case 43: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    r[rd] = uint64_t(int64_t(int16_t(LoadBE16(ea))));
                    if (op == 43 && ra != 0) r[ra] = ea;
                    break;
                }
                case 44:
                case 45: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    StoreBE16(ea, uint16_t(r[rd]));
                    if (op == 45 && ra != 0) r[ra] = ea;
                    break;
                }
                case 48:
                case 49: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    uint32_t bits = LoadBE32(ea);
                    float fv = 0.0f;
                    std::memcpy(&fv, &bits, sizeof(float));
                    f[rd] = double(fv);
                    if (op == 49 && ra != 0) r[ra] = ea;
                    break;
                }
                case 50:
                case 51: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    uint64_t bits = LoadBE64(ea);
                    std::memcpy(&f[rd], &bits, sizeof(double));
                    if (op == 51 && ra != 0) r[ra] = ea;
                    break;
                }
                case 52:
                case 53: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    float fv = float(f[rd]);
                    uint32_t bits = 0;
                    std::memcpy(&bits, &fv, sizeof(uint32_t));
                    StoreBE32(ea, bits);
                    if (op == 53 && ra != 0) r[ra] = ea;
                    break;
                }
                case 54:
                case 55: {
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(simm));
                    uint64_t bits = 0;
                    std::memcpy(&bits, &f[rd], sizeof(uint64_t));
                    StoreBE64(ea, bits);
                    if (op == 55 && ra != 0) r[ra] = ea;
                    break;
                }
                case 58: {
                    int16_t ds = int16_t(inst & 0xFFFCu);
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(ds));
                    uint32_t sub = inst & 3u;
                    if (sub == 2) r[rd] = uint64_t(int64_t(int32_t(LoadBE32(ea))));
                    else r[rd] = LoadBE64(ea);
                    if (sub == 1 && ra != 0) r[ra] = ea;
                    break;
                }
                case 59: {
                    uint32_t fxop = (inst >> 1) & 0x1Fu;
                    uint32_t rc_f = (inst >> 6) & 0x1Fu;
                    if (fxop == 18) f[rd] = double(float(f[ra] / f[rb]));
                    else if (fxop == 20) f[rd] = double(float(f[ra] - f[rb]));
                    else if (fxop == 21) f[rd] = double(float(f[ra] + f[rb]));
                    else if (fxop == 25) f[rd] = double(float(f[ra] * f[rc_f]));
                    break;
                }
                case 62: {
                    int16_t ds = int16_t(inst & 0xFFFCu);
                    uint32_t ea = uint32_t(((ra == 0) ? 0 : r[ra]) + int64_t(ds));
                    StoreBE64(ea, r[rd]);
                    if ((inst & 3u) == 1 && ra != 0) r[ra] = ea;
                    break;
                }
                case 63: {
                    uint32_t fxop = (inst >> 1) & 0x3FFu;
                    uint32_t fxop5 = (inst >> 1) & 0x1Fu;
                    uint32_t rc_f = (inst >> 6) & 0x1Fu;
                    if (fxop == 0 || fxop == 32) {
                        SetCRFieldFloat(cr, (rd >> 2) & 7u, f[ra], f[rb]);
                    } else if (fxop == 12) {
                        f[rd] = double(float(f[rb]));
                    } else if (fxop == 14 || fxop == 15) {
                        int32_t iv = static_cast<int32_t>(f[rb]);
                        uint64_t bits = uint32_t(iv);
                        std::memcpy(&f[rd], &bits, sizeof(double));
                    } else if (fxop == 40) {
                        f[rd] = -f[rb];
                    } else if (fxop == 72) {
                        f[rd] = f[rb];
                    } else if (fxop == 264) {
                        f[rd] = std::fabs(f[rb]);
                    } else if (fxop5 == 18) {
                        f[rd] = f[ra] / f[rb];
                    } else if (fxop5 == 20) {
                        f[rd] = f[ra] - f[rb];
                    } else if (fxop5 == 21) {
                        f[rd] = f[ra] + f[rb];
                    } else if (fxop5 == 23) {
                        f[rd] = (f[ra] >= 0.0) ? f[rc_f] : f[rb];
                    } else if (fxop5 == 25) {
                        f[rd] = f[ra] * f[rc_f];
                    } else if (fxop5 == 28) {
                        f[rd] = (f[ra] * f[rc_f]) - f[rb];
                    } else if (fxop5 == 29) {
                        f[rd] = (f[ra] * f[rc_f]) + f[rb];
                    }
                    break;
                }
                default:
                    break;
            }

            pc = next_pc;
        }

        std::snprintf(g_stage_buf, sizeof(g_stage_buf), "I:%u|L%u:%04X", resolved_imps, last_lib, last_ord);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

} // namespace

bool PpcRuntime::Initialize(uint8_t* guest_base, uint32_t entry_point) {
    g_base = guest_base;
    g_entry_point = (entry_point != 0) ? entry_point : 0x82880808u;
    std::snprintf(g_stage_buf, sizeof(g_stage_buf), "READY");
    return g_base != nullptr;
}

void PpcRuntime::StartMainGuestThread() {
    if (!g_base || g_running.exchange(true)) return;
    std::thread(GuestMainThreadEntry).detach();
}

PpcRuntimeStats PpcRuntime::GetStats() {
    PpcRuntimeStats st{};
    st.stage_name = g_stage_buf;
    st.dispatched_calls = g_dispatched_calls.load(std::memory_order_relaxed);
    return st;
}
