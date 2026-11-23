#include "tw2_vfs.h"
#include "xex_loader.h"
#include "xenos_gpu.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <android/log.h>

#define LOG_TAG "Witcher2HLE"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

struct KernelFileHandle {
    FILE* fp = nullptr;
    std::string xbox_path;
    uint64_t size = 0;
};

struct ControllerState {
    uint16_t buttons = 0;
    int16_t thumb_lx = 0;
    int16_t thumb_ly = 0;
    int16_t thumb_rx = 0;
    int16_t thumb_ry = 0;
    uint8_t left_trigger = 0;
    uint8_t right_trigger = 0;
};

std::mutex g_handle_mutex;
std::unordered_map<uint32_t, KernelFileHandle> g_file_handles;
std::atomic<uint32_t> g_next_handle{0x80001000u};
std::atomic<uint32_t> g_phys_alloc_cursor{0x10000000u};
std::atomic<uint32_t> g_virt_alloc_cursor{0x40000000u};
std::atomic<uint32_t> g_input_packet_num{1};
std::mutex g_input_mutex;
ControllerState g_pad{};

inline uint32_t ReadGuestBE32(uint8_t* base, uint32_t addr) {
    const uint8_t* p = base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t ReadGuestBE16(uint8_t* base, uint32_t addr) {
    const uint8_t* p = base + addr;
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

inline void WriteGuestBE32(uint8_t* base, uint32_t addr, uint32_t val) {
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 24) & 0xFF);
    p[1] = uint8_t((val >> 16) & 0xFF);
    p[2] = uint8_t((val >> 8) & 0xFF);
    p[3] = uint8_t(val & 0xFF);
}

inline void WriteGuestBE16(uint8_t* base, uint32_t addr, uint16_t val) {
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 8) & 0xFF);
    p[1] = uint8_t(val & 0xFF);
}

std::string ReadAnsiStringStruct(uint8_t* base, uint32_t ansi_str_ptr) {
    if (!base || ansi_str_ptr == 0) return {};
    uint16_t len = ReadGuestBE16(base, ansi_str_ptr);
    uint32_t buf_ptr = ReadGuestBE32(base, ansi_str_ptr + 4);
    if (buf_ptr == 0 || len == 0) return {};
    return std::string(reinterpret_cast<const char*>(base + buf_ptr), len);
}

} // namespace

extern "C" {

void HLE_SetControllerState(uint16_t buttons, float lx, float ly, float rx, float ry, float lt, float rt) {
    std::lock_guard<std::mutex> lock(g_input_mutex);
    g_pad.buttons = buttons;
    g_pad.thumb_lx = static_cast<int16_t>(lx * 32767.0f);
    g_pad.thumb_ly = static_cast<int16_t>(ly * 32767.0f);
    g_pad.thumb_rx = static_cast<int16_t>(rx * 32767.0f);
    g_pad.thumb_ry = static_cast<int16_t>(ry * 32767.0f);
    g_pad.left_trigger = static_cast<uint8_t>(lt * 255.0f);
    g_pad.right_trigger = static_cast<uint8_t>(rt * 255.0f);
    g_input_packet_num.fetch_add(1);
}

uint32_t HLE_XamInputGetState(uint32_t user_index, uint32_t flags, uint32_t state_ptr) {
    if (user_index != 0) return 0x0000048Fu; // ERROR_DEVICE_NOT_CONNECTED
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    if (!base || state_ptr == 0) return 0x00000057u;

    ControllerState snap{};
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        snap = g_pad;
    }

    WriteGuestBE32(base, state_ptr + 0, g_input_packet_num.load());
    WriteGuestBE16(base, state_ptr + 4, snap.buttons);
    base[state_ptr + 6] = snap.left_trigger;
    base[state_ptr + 7] = snap.right_trigger;
    WriteGuestBE16(base, state_ptr + 8, static_cast<uint16_t>(snap.thumb_lx));
    WriteGuestBE16(base, state_ptr + 10, static_cast<uint16_t>(snap.thumb_ly));
    WriteGuestBE16(base, state_ptr + 12, static_cast<uint16_t>(snap.thumb_rx));
    WriteGuestBE16(base, state_ptr + 14, static_cast<uint16_t>(snap.thumb_ry));
    return 0;
}

uint32_t HLE_NtOpenFile(uint32_t handle_out_ptr, uint32_t obj_attr_ptr, uint32_t io_status_ptr) {
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    if (!base || obj_attr_ptr == 0) return 0xC000000Du;

    uint32_t name_struct_ptr = ReadGuestBE32(base, obj_attr_ptr + 4);
    std::string path = ReadAnsiStringStruct(base, name_struct_ptr);
    FILE* fp = Tw2Vfs::OpenXboxFile(path, "rb");
    if (!fp) {
        if (io_status_ptr) WriteGuestBE32(base, io_status_ptr, 0xC0000034u);
        return 0xC0000034u;
    }

    uint32_t h = g_next_handle.fetch_add(4);
    {
        std::lock_guard<std::mutex> lock(g_handle_mutex);
        g_file_handles[h] = KernelFileHandle{fp, path, Tw2Vfs::GetFileSize(path)};
    }

    if (handle_out_ptr) WriteGuestBE32(base, handle_out_ptr, h);
    if (io_status_ptr) {
        WriteGuestBE32(base, io_status_ptr, 0);
        WriteGuestBE32(base, io_status_ptr + 4, 1);
    }
    return 0;
}

uint32_t HLE_NtReadFile(uint32_t file_handle, uint32_t io_status_ptr, uint32_t buffer_ptr,
                      uint32_t length, uint32_t byte_offset_ptr) {
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    if (!base || buffer_ptr == 0) return 0xC000000Du;

    FILE* fp = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_handle_mutex);
        auto it = g_file_handles.find(file_handle);
        if (it == g_file_handles.end()) return 0xC0000008u;
        fp = it->second.fp;
    }

    if (byte_offset_ptr != 0) {
        uint64_t hi = ReadGuestBE32(base, byte_offset_ptr);
        uint64_t lo = ReadGuestBE32(base, byte_offset_ptr + 4);
        int64_t offset = static_cast<int64_t>((hi << 32) | lo);
        if (offset >= 0) {
            fseeko(fp, static_cast<off_t>(offset), SEEK_SET);
        }
    }

    size_t read_bytes = std::fread(base + buffer_ptr, 1, length, fp);
    if (io_status_ptr) {
        WriteGuestBE32(base, io_status_ptr, 0);
        WriteGuestBE32(base, io_status_ptr + 4, static_cast<uint32_t>(read_bytes));
    }
    return 0;
}

uint32_t HLE_NtClose(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_file_handles.find(handle);
    if (it != g_file_handles.end()) {
        if (it->second.fp) std::fclose(it->second.fp);
        g_file_handles.erase(it);
    }
    return 0;
}

uint32_t HLE_NtAllocateVirtualMemory(uint32_t base_addr_ptr, uint32_t region_size_ptr) {
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    if (!base || !base_addr_ptr || !region_size_ptr) return 0xC000000Du;

    uint32_t req_addr = ReadGuestBE32(base, base_addr_ptr);
    uint32_t req_size = ReadGuestBE32(base, region_size_ptr);
    uint32_t aligned_size = (req_size + 0xFFFFu) & ~0xFFFFu;

    if (req_addr == 0) {
        req_addr = g_virt_alloc_cursor.fetch_add(aligned_size);
    }
    WriteGuestBE32(base, base_addr_ptr, req_addr);
    WriteGuestBE32(base, region_size_ptr, aligned_size);
    return 0;
}

uint32_t HLE_MmAllocatePhysicalMemoryEx(uint32_t size, uint32_t alignment) {
    uint32_t align = (alignment < 4096u) ? 4096u : alignment;
    uint32_t cur = g_phys_alloc_cursor.load();
    uint32_t aligned = (cur + align - 1u) & ~(align - 1u);
    g_phys_alloc_cursor.store(aligned + size);
    return aligned;
}

uint32_t HLE_KeDelayExecutionThread(int64_t interval_100ns) {
    if (interval_100ns < 0) {
        uint64_t us = static_cast<uint64_t>(-interval_100ns) / 10ULL;
        if (us > 0) usleep(static_cast<useconds_t>(us));
    } else {
        sched_yield();
    }
    return 0;
}

uint64_t HLE_KeQueryPerformanceCounter() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 50000000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 20ULL;
}

void HLE_VdInitializeRingBuffer(uint32_t addr, uint32_t size_log2) {
    XenosGpu::InitRingBuffer(addr, size_log2);
}

void HLE_VdSwap() {
    XenosGpu::NotifyVdSwap();
}

void HLE_InitRuntimeSubsystem() {
    const auto& vfs = Tw2Vfs::GetStats();
    LOGI("HLE Runtime Ready | VFS=%d | Root=%s | Files=%u | DZIP=%u",
         (int)vfs.mounted, vfs.root_path.c_str(), vfs.indexed_files, vfs.dzip_archives);
}

} // extern "C"
