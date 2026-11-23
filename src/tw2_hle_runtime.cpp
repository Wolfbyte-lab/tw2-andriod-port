#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <android/log.h>

#define LOG_TAG "Witcher2HLE"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

extern "C" const char* VFS_GetActiveDiscRoot() __attribute__((weak));
extern "C" void Xenos_SubmitCommandBuffer(const uint8_t* guest_base, uint32_t cmd_addr, uint32_t dword_count) __attribute__((weak));

namespace {

std::mutex g_hle_mutex;
std::atomic<uint32_t> g_next_virtual_alloc{0x88000000u};
std::atomic<uint32_t> g_next_phys_alloc{0xA2000000u};
std::atomic<uint32_t> g_next_tls_slot{1u};
std::atomic<uint32_t> g_next_handle{0x00001000u};

struct GuestFileHandle {
    int fd = -1;
    std::string host_path;
    uint64_t size = 0;
    uint64_t pos = 0;
};

std::unordered_map<uint32_t, GuestFileHandle> g_handles;
thread_local uint32_t t_tls_slots[256] = {0};

uint16_t g_pad_buttons = 0;
float g_pad_lx = 0.0f;
float g_pad_ly = 0.0f;
float g_pad_rx = 0.0f;
float g_pad_ry = 0.0f;
float g_pad_lt = 0.0f;
float g_pad_rt = 0.0f;

inline bool IsValidPtr(uint32_t addr) {
    return addr != 0 && ((addr < 0x90000000u) || (addr >= 0xA0000000u && addr < 0xE0000000u));
}

inline uint32_t GLoad32(const uint8_t* base, uint32_t addr) {
    if (!base || !IsValidPtr(addr)) return 0;
    const uint8_t* p = base + addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t GLoad16(const uint8_t* base, uint32_t addr) {
    if (!base || !IsValidPtr(addr)) return 0;
    const uint8_t* p = base + addr;
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

inline void GStore32(uint8_t* base, uint32_t addr, uint32_t val) {
    if (!base || !IsValidPtr(addr)) return;
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 24) & 0xFF);
    p[1] = uint8_t((val >> 16) & 0xFF);
    p[2] = uint8_t((val >> 8) & 0xFF);
    p[3] = uint8_t(val & 0xFF);
}

inline void GStore64(uint8_t* base, uint32_t addr, uint64_t val) {
    GStore32(base, addr, uint32_t(val >> 32));
    GStore32(base, addr + 4, uint32_t(val & 0xFFFFFFFFu));
}

inline void GStore16(uint8_t* base, uint32_t addr, uint16_t val) {
    if (!base || !IsValidPtr(addr)) return;
    uint8_t* p = base + addr;
    p[0] = uint8_t((val >> 8) & 0xFF);
    p[1] = uint8_t(val & 0xFF);
}

std::string ResolveCaseInsensitivePath(const std::string& root, const std::string& rel_path) {
    std::string cur = root;
    size_t start = 0;
    while (start < rel_path.size()) {
        size_t slash = rel_path.find('/', start);
        std::string part = (slash == std::string::npos)
            ? rel_path.substr(start)
            : rel_path.substr(start, slash - start);
        start = (slash == std::string::npos) ? rel_path.size() : (slash + 1);
        if (part.empty() || part == ".") continue;

        std::string direct = cur + "/" + part;
        struct stat st{};
        if (stat(direct.c_str(), &st) == 0) {
            cur = direct;
            continue;
        }

        DIR* dir = opendir(cur.c_str());
        if (!dir) {
            cur = direct;
            continue;
        }
        bool matched = false;
        struct dirent* ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            if (strcasecmp(ent->d_name, part.c_str()) == 0) {
                cur += "/";
                cur += ent->d_name;
                matched = true;
                break;
            }
        }
        closedir(dir);
        if (!matched) {
            cur = direct;
        }
    }
    return cur;
}

std::string MapGuestPathToHost(const std::string& raw_guest_path) {
    std::string p = raw_guest_path;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    size_t colon = p.find(':');
    if (colon != std::string::npos) {
        p = p.substr(colon + 1);
    }
    while (!p.empty() && p[0] == '/') {
        p.erase(p.begin());
    }
    const char* root = VFS_GetActiveDiscRoot ? VFS_GetActiveDiscRoot() : "/storage/emulated/0/Download/1/Witcher2";
    return ResolveCaseInsensitivePath(root, p);
}

std::string ReadGuestAnsiString(const uint8_t* base, uint32_t ansi_str_ptr) {
    if (!base || !IsValidPtr(ansi_str_ptr)) return "";
    uint16_t len = GLoad16(base, ansi_str_ptr);
    uint32_t buf_ptr = GLoad32(base, ansi_str_ptr + 4);
    if (!IsValidPtr(buf_ptr) || len == 0 || len > 1024) return "";
    return std::string(reinterpret_cast<const char*>(base + buf_ptr), len);
}

uint32_t HandleXboxKrnlOrdinal(uint32_t ord, uint64_t* r, uint8_t* base) {
    switch (ord) {
        // TLS Management (Critical for MSVC C++ Runtime _xstart)
        case 0x009B: { // KeTlsAlloc
            uint32_t slot = g_next_tls_slot.fetch_add(1,
