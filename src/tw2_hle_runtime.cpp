#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <android/log.h>
#include "tw2_vfs.h"
#include "xenos_gpu.h"

#define LOG_TAG "Witcher2HLE"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

std::mutex g_hle_mutex;
uint32_t g_virt_heap = 0x88000000u;
uint32_t g_phys_heap = 0xA0000000u;
uint32_t g_next_tls = 1;
uint32_t g_next_handle = 0x00001000u;
std::unordered_map<uint32_t, uint64_t> g_tls_slots;

struct OpenGuestFile {
    std::string host_path;
    uint64_t offset;
    uint64_t size;
};
std::unordered_map<uint32_t, OpenGuestFile> g_open_files;

uint16_t g_buttons = 0;
float g_lx = 0.0f, g_ly = 0.0f, g_rx = 0.0f, g_ry = 0.0f, g_lt = 0.0f, g_rt = 0.0f;

inline bool ValidGuest(uint32_t a) {
    return (a >= 0x00010000u && a < 0x90000000u) || (a >= 0xA0000000u && a < 0xE0000000u);
}

inline uint32_t ReadBE32(const uint8_t* base, uint32_t addr) {
    if (!base || !ValidGuest(addr)) return 0;
    const uint8_t* p = base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t ReadBE16(const uint8_t* base, uint32_t addr) {
    if (!base || !ValidGuest(addr)) return 0;
    const uint8_t* p = base + addr;
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

inline void WriteBE32(uint8_t* base, uint32_t addr, uint32_t val) {
    if (!base || !ValidGuest(addr)) return;
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 24) & 0xFF);
    p[1] = uint8_t((val >> 16) & 0xFF);
    p[2] = uint8_t((val >> 8) & 0xFF);
    p[3] = uint8_t(val & 0xFF);
}

inline void WriteBE64(uint8_t* base, uint32_t addr, uint64_t val) {
    WriteBE32(base, addr, uint32_t(val >> 32));
    WriteBE32(base, addr + 4, uint32_t(val & 0xFFFFFFFFu));
}

inline void WriteBE16(uint8_t* base, uint32_t addr, uint16_t val) {
    if (!base || !ValidGuest(addr)) return;
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 8) & 0xFF);
    p[1] = uint8_t(val & 0xFF);
}

uint32_t AllocVirtual(uint8_t* base, uint32_t size) {
    std::lock_guard<std::mutex> lock(g_hle_mutex);
    uint32_t aligned = (size == 0) ? 0x1000u : ((size + 0xFFFu) & ~0xFFFu);
    if (g_virt_heap + aligned >= 0x8DF00000u) return 0;
    uint32_t addr = g_virt_heap;
    g_virt_heap += aligned;
    if (base) std::memset(base + addr, 0, aligned);
    return addr;
}

uint32_t AllocPhysical(uint8_t* base, uint32_t size) {
    std::lock_guard<std::mutex> lock(g_hle_mutex);
    uint32_t aligned = (size == 0) ? 0x1000u : ((size + 0xFFFu) & ~0xFFFu);
    if (g_phys_heap + aligned >= 0xDC000000u) return 0;
    uint32_t addr = g_phys_heap;
    g_phys_heap += aligned;
    if (base) std::memset(base + addr, 0, aligned);
    return addr;
}

uint64_t GetCurrentFileTime100ns() {
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    auto elapsed = duration_cast<nanoseconds>(steady_clock::now() - start).count();
    return 0x01D0000000000000ULL + static_cast<uint64_t>(elapsed / 100);
}

std::string ReadAnsiStringStruct(const uint8_t* base, uint32_t str_struct_addr) {
    if (!base || !ValidGuest(str_struct_addr)) return "";
    uint16_t len = ReadBE16(base, str_struct_addr);
    uint32_t buf_ptr = ReadBE32(base, str_struct_addr + 4);
    if (len == 0 || !ValidGuest(buf_ptr)) return "";
    std::string out;
    out.reserve(len);
    for (uint16_t i = 0; i < len && ValidGuest(buf_ptr + i); ++i) {
        char c = static_cast<char>(base[buf_ptr + i]);
        if (c == 0) break;
        out.push_back(c);
    }
    return out;
}

} // namespace

extern "C" void HLE_InitRuntimeSubsystem() {
    LOGI("Xbox 360 Kernel / REDengine HLE Subsystem Initialized");
}

extern "C" void HLE_SetControllerState(
        uint16_t buttons, float lx, float ly, float rx, float ry, float lt, float rt) {
    g_buttons = buttons;
    g_lx = lx;
    g_ly = ly;
    g_rx = rx;
    g_ry = ry;
    g_lt = lt;
    g_rt = rt;
}

extern "C" uint32_t HLE_DispatchKernelSyscall(uint32_t target, uint64_t* r, uint8_t* base) {
    uint32_t ord = target & 0xFFFFu;

    switch (ord) {
        case 0x00CC: // NtAllocateVirtualMemory(BaseAddrPtr, RegionSizePtr, AllocType, Protect, MemType)
        case 0x00CD: {
            uint32_t base_ptr = uint32_t(r[3]);
            uint32_t size_ptr = uint32_t(r[4]);
            uint32_t req_size = ValidGuest(size_ptr) ? ReadBE32(base, size_ptr) : 0x10000u;
            uint32_t addr = AllocVirtual(base, req_size);
            if (ValidGuest(base_ptr)) WriteBE32(base, base_ptr, addr);
            if (ValidGuest(size_ptr)) WriteBE32(base, size_ptr, (req_size + 0xFFFu) & ~0xFFFu);
            r[3] = (addr != 0) ? 0u : 0xC0000017u;
            return uint32_t(r[3]);
        }
        case 0x00B8: // MmAllocatePhysicalMemoryEx
        case 0x00B9: {
            uint32_t size = uint32_t(r[4]);
            r[3] = AllocPhysical(base, size);
            return 0;
        }
        case 0x00CE: // NtFreeVirtualMemory
        case 0x00BA: // MmFreePhysicalMemory
            r[3] = 0;
            return 0;

        case 0x00A1: // KeQuerySystemTime(PLARGE_INTEGER)
        case 0x00A2: {
            uint32_t out_ptr = uint32_t(r[3]);
            uint64_t ft = GetCurrentFileTime100ns();
            if (ValidGuest(out_ptr)) WriteBE64(base, out_ptr, ft);
            r[3] = ft;
            return 0;
        }
        case 0x009F: { // KeQueryPerformanceFrequency
            r[3] = 50000000ULL;
            return 0;
        }
        case 0x009E: { // KeQueryPerformanceCounter
            uint64_t ticks = GetCurrentFileTime100ns() * 5ULL;
            if (ValidGuest(uint32_t(r[3]))) WriteBE64(base, uint32_t(r[3]), ticks);
            r[3] = ticks;
            return 0;
        }

        case 0x00DC: // KeTlsAlloc
        case 0x0246: {
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            uint32_t slot = g_next_tls++;
            g_tls_slots[slot] = 0;
            r[3] = slot;
            return 0;
        }
        case 0x00DD: // KeTlsGetValue
        case 0x0247: {
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            r[3] = g_tls_slots[uint32_t(r[3])];
            return 0;
        }
        case 0x00DE: // KeTlsSetValue
        case 0x0248: {
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            g_tls_slots[uint32_t(r[3])] = r[4];
            r[3] = 1;
            return 0;
        }

        case 0x012B: // RtlInitializeCriticalSection
        case 0x012C: {
            uint32_t cs = uint32_t(r[3]);
            if (ValidGuest(cs)) {
                WriteBE32(base, cs + 0, 0);
                WriteBE32(base, cs + 4, 0xFFFFFFFFu); // LockCount = -1 (unlocked)
                WriteBE32(base, cs + 8, 0);
                WriteBE32(base, cs + 12, 0);
            }
            r[3] = 0;
            return 0;
        }
        case 0x0128: // RtlEnterCriticalSection
        case 0x0129: // RtlLeaveCriticalSection
        case 0x012A:
            r[3] = 0;
            return 0;

        case 0x00D3: // NtCreateFile
        case 0x00E4: { // NtOpenFile
            uint32_t handle_ptr = uint32_t(r[3]);
            uint32_t obj_attr = uint32_t(r[5]);
            uint32_t io_status = uint32_t(r[6]);
            std::string guest_path;
            if (ValidGuest(obj_attr)) {
                uint32_t name_ptr = ReadBE32(base, obj_attr + 4);
                guest_path = ReadAnsiStringStruct(base, name_ptr);
            }
            std::string root = Tw2Vfs::GetStats().root_path;
            std::string fname = guest_path;
            size_t slash = fname.find_last_of("\\/");
            if (slash != std::string::npos) fname = fname.substr(slash + 1);
            std::string full_host = root + "/" + fname;

            std::ifstream test_f(full_host, std::ios::binary | std::ios::ate);
            if (test_f.is_open() && !fname.empty()) {
                uint64_t fsz = static_cast<uint64_t>(test_f.tellg());
                std::lock_guard<std::mutex> lock(g_hle_mutex);
                uint32_t h = g_next_handle++;
                g_open_files[h] = {full_host, 0, fsz};
                if (ValidGuest(handle_ptr)) WriteBE32(base, handle_ptr, h);
                if (ValidGuest(io_status)) {
                    WriteBE32(base, io_status, 0);
                    WriteBE32(base, io_status + 4, 1);
                }
                LOGI("VFS Opened Guest File: %s -> %s (%llu bytes)", guest_path.c_str(), full_host.c_str(), (unsigned long long)fsz);
                r[3] = 0;
                return 0;
            }
            r[3] = 0xC0000034u; // STATUS_OBJECT_NAME_NOT_FOUND
            return uint32_t(r[3]);
        }

        case 0x00F0: { // NtReadFile
            uint32_t h = uint32_t(r[3]);
            uint32_t io_status = uint32_t(r[7]);
            uint32_t buf_addr = uint32_t(r[8]);
            uint32_t length = uint32_t(r[9]);
            uint32_t offset_ptr = uint32_t(r[10]);

            OpenGuestFile gf{};
            {
                std::lock_guard<std::mutex> lock(g_hle_mutex);
                auto it = g_open_files.find(h);
                if (it == g_open_files.end()) {
                    r[3] = 0xC0000008u;
                    return uint32_t(r[3]);
                }
                gf = it->second;
            }
            if (ValidGuest(offset_ptr)) {
                uint64_t hi = ReadBE32(base, offset_ptr);
                uint64_t lo = ReadBE32(base, offset_ptr + 4);
                gf.offset = (hi << 32) | lo;
            }
            std::ifstream inf(gf.host_path, std::ios::binary);
            if (inf.is_open() && ValidGuest(buf_addr) && length > 0) {
                inf.seekg(static_cast<std::streamoff>(gf.offset), std::ios::beg);
                inf.read(reinterpret_cast<char*>(base + buf_addr), length);
                uint32_t got = static_cast<uint32_t>(inf.gcount());
                {
                    std::lock_guard<std::mutex> lock(g_hle_mutex);
                    g_open_files[h].offset = gf.offset + got;
                }
                if (ValidGuest(io_status)) {
                    WriteBE32(base, io_status, 0);
                    WriteBE32(base, io_status + 4, got);
                }
                r[3] = 0;
                return 0;
            }
            r[3] = 0xC0000011u;
            return uint32_t(r[3]);
        }

        case 0x01BE: // VdQueryVideoMode(XVIDEO_MODE*)
        case 0x01BF: {
            uint32_t mode_ptr = uint32_t(r[3]);
            if (ValidGuest(mode_ptr)) {
                WriteBE32(base, mode_ptr + 0, 1280); // dwDisplayWidth
                WriteBE32(base, mode_ptr + 4, 720);  // dwDisplayHeight
                WriteBE32(base, mode_ptr + 8, 0);    // fIsInterlaced
                WriteBE32(base, mode_ptr + 12, 1);   // fIsWideScreen
                WriteBE32(base, mode_ptr + 16, 1);   // fIsHiDef
                WriteBE32(base, mode_ptr + 20, 0x42700000u); // 60.0f RefreshRate
                WriteBE32(base, mode_ptr + 24, 1);   // VideoStandard
            }
            r[3] = 0;
            return 0;
        }

        case 0x0190: // XamInputGetState(dwUserIndex, dwFlags, pState)
        case 0x0191: {
            uint32_t state_ptr = uint32_t(r[5]);
            static uint32_t pkt = 1;
            if (ValidGuest(state_ptr)) {
                WriteBE32(base, state_ptr + 0, pkt++);
                WriteBE16(base, state_ptr + 4, g_buttons);
                base[state_ptr + 6] = uint8_t(g_lt * 255.0f);
                base[state_ptr + 7] = uint8_t(g_rt * 255.0f);
                WriteBE16(base, state_ptr + 8, uint16_t(int16_t(g_lx * 32767.0f)));
                WriteBE16(base, state_ptr + 10, uint16_t(int16_t(g_ly * 32767.0f)));
                WriteBE16(base, state_ptr + 12, uint16_t(int16_t(g_rx * 32767.0f)));
                WriteBE16(base, state_ptr + 14, uint16_t(int16_t(g_ry * 32767.0f)));
            }
            r[3] = 0;
            return 0;
        }

        default: {
            // Heuristic heap allocator fallback if caller passes a valid guest output pointer + size
            uint32_t a0 = uint32_t(r[3]);
            uint32_t a1 = uint32_t(r[4]);
            if (ValidGuest(a0) && ValidGuest(a1)) {
                uint32_t sz = ReadBE32(base, a1);
                if (sz >= 0x1000u && sz <= 0x04000000u && ReadBE32(base, a0) == 0) {
                    uint32_t ptr = AllocVirtual(base, sz);
                    if (ptr != 0) {
                        WriteBE32(base, a0, ptr);
                        r[3] = 0;
                        return 0;
                    }
                }
            }
            r[3] = 0;
            return 0;
        }
    }
}
