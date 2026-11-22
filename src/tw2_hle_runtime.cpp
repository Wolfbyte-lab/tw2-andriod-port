here#include "tw2_vfs.h"
#include "xex_loader.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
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

std::mutex g_handle_mutex;
std::unordered_map<uint32_t, KernelFileHandle> g_file_handles;
std::atomic<uint32_t> g_next_handle{0x80001000u};
std::atomic<uint32_t> g_phys_alloc_cursor{0x10000000u}; // ذاكرة فيزيائية من 256MB إلى 512MB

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

std::string ReadAnsiStringStruct(uint8_t* base, uint32_t ansi_str_ptr) {
    if (!base || ansi_str_ptr == 0) return {};
    uint16_t len = ReadGuestBE16(base, ansi_str_ptr);
    uint32_t buf_ptr = ReadGuestBE32(base, ansi_str_ptr + 4);
    if (buf_ptr == 0 || len == 0) return {};
    return std::string(reinterpret_cast<const char*>(base + buf_ptr), len);
}

} // namespace

extern "C" {

const char* VFS_GetActiveDiscRoot() {
    return Tw2Vfs::GetStats().root_path.c_str();
}

uint32_t HLE_NtOpenFile(uint32_t handle_out_ptr, uint32_t obj_attr_ptr, uint32_t io_status_ptr) {
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    if (!base || obj_attr_ptr == 0) return 0xC000000Du; // STATUS_INVALID_PARAMETER

    uint32_t name_struct_ptr = ReadGuestBE32(base, obj_attr_ptr + 4);
    std::string path = ReadAnsiStringStruct(base, name_struct_ptr);
    FILE* fp = Tw2Vfs::OpenXboxFile(path, "rb");
    if (!fp) {
        if (io_status_ptr) WriteGuestBE32(base, io_status_ptr, 0xC0000034u);
        return 0xC0000034u; // STATUS_OBJECT_NAME_NOT_FOUND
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
    return 0; // STATUS_SUCCESS
}

uint32_t HLE_NtReadFile(uint32_t file_handle, uint32_t io_status_ptr, uint32_t buffer_ptr,
                      uint32_t length, uint32_t byte_offset_ptr) {
    uint8_t* base = XexLoader::GetGuestMemoryBase();
    if (!base || buffer_ptr == 0) return 0xC000000Du;

    FILE* fp = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_handle_mutex);
        auto it = g_file_handles.find(file_handle);
        if (it == g_file_handles.end()) return 0xC0000008u; // STATUS_INVALID_HANDLE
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

void HLE_InitRuntimeSubsystem() {
    const auto& vfs = Tw2Vfs::GetStats();
    LOGI("HLE Runtime Initialized | VFS Mounted=%d | Root=%s | Files=%u",
         (int)vfs.mounted, vfs.root_path.c_str(), vfs.indexed_files);
}

} // extern "C"
