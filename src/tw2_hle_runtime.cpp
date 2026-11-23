#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>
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

uint32_t g_xenos_ring_base = 0;
uint32_t g_xenos_ring_size = 0;
uint32_t g_xenos_rptr_wb_addr = 0;
uint32_t g_xenos_last_wptr = 0;
uint32_t g_xenos_gfx_cb = 0;
uint32_t g_xenos_gfx_ctx = 0;

struct OpenGuestFile {
    std::string host_path;
    uint64_t offset;
    uint64_t size;
    bool is_dir;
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

std::string ToLowerStr(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ResolveGuestHostFile(const std::string& guest_path, std::string& out_host, uint64_t& out_size, bool& out_dir) {
    std::string root = Tw2Vfs::GetStats().root_path;
    if (root.empty() || guest_path.empty()) return false;

    std::string cleaned = guest_path;
    std::replace(cleaned.begin(), cleaned.end(), '\\', '/');

    // Strip Xbox device prefixes like \Device\CdRom0\, game:\, d:\, etc.
    size_t colon = cleaned.find(':');
    if (colon != std::string::npos) {
        cleaned = cleaned.substr(colon + 1);
    }
    const char* prefixes[] = {"/device/cdrom0/", "/device/harddisk0/partition1/", "device/cdrom0/"};
    std::string low = ToLowerStr(cleaned);
    for (const char* pfx : prefixes) {
        size_t plen = std::strlen(pfx);
        if (low.compare(0, plen, pfx) == 0) {
            cleaned = cleaned.substr(plen);
            break;
        }
    }
    while (!cleaned.empty() && cleaned.front() == '/') cleaned.erase(cleaned.begin());

    std::string fname = cleaned;
    size_t slash = fname.find_last_of('/');
    if (slash != std::string::npos) fname = fname.substr(slash + 1);

    std::vector<std::string> candidates;
    if (!cleaned.empty()) candidates.push_back(root + "/" + cleaned);
    if (!fname.empty()) candidates.push_back(root + "/" + fname);

    for (const auto& cand : candidates) {
        struct stat st{};
        if (stat(cand.c_str(), &st) == 0) {
            out_host = cand;
            out_dir = S_ISDIR(st.st_mode);
            out_size = out_dir ? 0 : static_cast<uint64_t>(st.st_size);
            return true;
        }
    }

    // Case-insensitive fallback scan in VFS root
    if (!fname.empty()) {
        std::string target_low = ToLowerStr(fname);
        DIR* d = opendir(root.c_str());
        if (d) {
            struct dirent* ent = nullptr;
            while ((ent = readdir(d)) != nullptr) {
                if (ToLowerStr(ent->d_name) == target_low) {
                    std::string full = root + "/" + ent->d_name;
                    struct stat st{};
                    if (stat(full.c_str(), &st) == 0) {
                        closedir(d);
                        out_host = full;
                        out_dir = S_ISDIR(st.st_mode);
                        out_size = out_dir ? 0 : static_cast<uint64_t>(st.st_size);
                        return true;
                    }
                }
            }
            closedir(d);
        }
    }
    return false;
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

extern "C" void HLE_NotifyGpuMmioWrite(uint32_t addr, uint32_t val, uint8_t* base) {
    uint32_t reg = addr & 0xFFFFu;
    if (reg == 0x0714u || reg == 0x0710u) {
        g_xenos_last_wptr = val;
        if (base && ValidGuest(g_xenos_rptr_wb_addr)) {
            WriteBE32(base, g_xenos_rptr_wb_addr, val);
        }
    }
}

extern "C" uint32_t HLE_DispatchKernelSyscall(uint32_t target, uint64_t* r, uint8_t* base) {
    uint32_t ord = target & 0xFFFFu;

    if (base && ValidGuest(g_xenos_rptr_wb_addr)) {
        WriteBE32(base, g_xenos_rptr_wb_addr, g_xenos_last_wptr);
    }

    switch (ord) {
        // --- Memory Management ---
        case 0x00CC: { // NtAllocateVirtualMemory
            uint32_t base_ptr = uint32_t(r[3]);
            uint32_t size_ptr = uint32_t(r[4]);
            uint32_t req_size = ValidGuest(size_ptr) ? ReadBE32(base, size_ptr) : 0x10000u;
            uint32_t addr = AllocVirtual(base, req_size);
            if (ValidGuest(base_ptr)) WriteBE32(base, base_ptr, addr);
            if (ValidGuest(size_ptr)) WriteBE32(base, size_ptr, (req_size + 0xFFFu) & ~0xFFFu);
            r[3] = (addr != 0) ? 0u : 0xC0000017u;
            return uint32_t(r[3]);
        }
        case 0x00CD: // NtFreeVirtualMemory
        case 0x00CE: // NtProtectVirtualMemory
        case 0x00BA: // MmFreePhysicalMemory
        case 0x00BF: // MmUnmapIoSpace
            r[3] = 0;
            return 0;

        case 0x00CF: { // NtQueryVirtualMemory
            uint32_t query_addr = uint32_t(r[3]);
            uint32_t info_ptr = uint32_t(r[5]);
            if (ValidGuest(info_ptr)) {
                WriteBE32(base, info_ptr + 0, query_addr & ~0xFFFu);
                WriteBE32(base, info_ptr + 4, 0x82000000u);
                WriteBE32(base, info_ptr + 8, 0x04u);
                WriteBE32(base, info_ptr + 12, 0x01000000u);
                WriteBE32(base, info_ptr + 16, 0x1000u);
                WriteBE32(base, info_ptr + 20, 0x04u);
                WriteBE32(base, info_ptr + 24, 0x20000u);
            }
            r[3] = 0;
            return 0;
        }
        case 0x00B8: // MmAllocatePhysicalMemory
        case 0x00B9: { // MmAllocatePhysicalMemoryEx
            uint32_t size = uint32_t(r[4]);
            r[3] = AllocPhysical(base, size);
            return 0;
        }
        case 0x00BD: { // MmGetPhysicalAddress
            r[3] = uint32_t(r[3]) & 0x1FFFFFFFu;
            return 0;
        }
        case 0x00BE: { // MmMapIoSpace
            r[3] = uint32_t(r[3]);
            return 0;
        }
        case 0x00C2: { // MmQueryAddressProtect
            r[3] = 0x04;
            return 0;
        }
        case 0x00C4: { // MmQueryAllocationSize
            r[3] = 0x10000;
            return 0;
        }

        // --- Time & Performance Counters ---
        case 0x00A1: // KeQuerySystemTime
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

        // --- Thread Local Storage & Critical Sections ---
        case 0x00DC: // KeTlsAlloc
        case 0x0246: {
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            uint32_t slot = g_next_tls++;
            g_tls_slots[slot] = 0;
            r[3] = slot;
            return 0;
        }
        case 0x00DD: // KeTlsFree
            r[3] = 1;
            return 0;
        case 0x00DE: // KeTlsGetValue
        case 0x0247: {
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            r[3] = g_tls_slots[uint32_t(r[3])];
            return 0;
        }
        case 0x00DF: // KeTlsSetValue
        case 0x0248: {
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            g_tls_slots[uint32_t(r[3])] = r[4];
            r[3] = 1;
            return 0;
        }
        case 0x012B: // RtlInitializeCriticalSection
        case 0x012C: { // RtlInitializeCriticalSectionAndSpinCount
            uint32_t cs = uint32_t(r[3]);
            if (ValidGuest(cs)) {
                WriteBE32(base, cs + 0, 0);
                WriteBE32(base, cs + 4, 0xFFFFFFFFu);
                WriteBE32(base, cs + 8, 0);
                WriteBE32(base, cs + 12, 0);
            }
            r[3] = 0;
            return 0;
        }
        case 0x013C: // RtlTryEnterCriticalSection
            r[3] = 1;
            return 0;
        case 0x0128: // RtlEnterCriticalSection
        case 0x0129:
        case 0x012A:
        case 0x012E: // RtlLeaveCriticalSection
            r[3] = 0;
            return 0;

        // --- File System & VFS ---
        case 0x00D2: { // NtClose
            uint32_t h = uint32_t(r[3]);
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            g_open_files.erase(h);
            r[3] = 0;
            return 0;
        }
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
            std::string host_path;
            uint64_t fsz = 0;
            bool is_dir = false;
            if (ResolveGuestHostFile(guest_path, host_path, fsz, is_dir)) {
                std::lock_guard<std::mutex> lock(g_hle_mutex);
                uint32_t h = g_next_handle++;
                g_open_files[h] = {host_path, 0, fsz, is_dir};
                if (ValidGuest(handle_ptr)) WriteBE32(base, handle_ptr, h);
                if (ValidGuest(io_status)) {
                    WriteBE32(base, io_status, 0);
                    WriteBE32(base, io_status + 4, 1);
                }
                LOGI("VFS Open OK: %s -> %s (%llu bytes)", guest_path.c_str(), host_path.c_str(), (unsigned long long)fsz);
                r[3] = 0;
                return 0;
            }
            if (ValidGuest(io_status)) {
                WriteBE32(base, io_status, 0xC0000034u);
                WriteBE32(base, io_status + 4, 0);
            }
            r[3] = 0xC0000034u;
            return uint32_t(r[3]);
        }
        case 0x00ED: { // NtQueryFullAttributesFile(ObjectAttributes, FileNetworkOpenInformation)
            uint32_t obj_attr = uint32_t(r[3]);
            uint32_t info_ptr = uint32_t(r[4]);
            std::string guest_path;
            if (ValidGuest(obj_attr)) {
                uint32_t name_ptr = ReadBE32(base, obj_attr + 4);
                guest_path = ReadAnsiStringStruct(base, name_ptr);
            }
            std::string host_path;
            uint64_t fsz = 0;
            bool is_dir = false;
            if (ResolveGuestHostFile(guest_path, host_path, fsz, is_dir)) {
                if (ValidGuest(info_ptr)) {
                    uint64_t ft = GetCurrentFileTime100ns();
                    WriteBE64(base, info_ptr + 0x00, ft);
                    WriteBE64(base, info_ptr + 0x08, ft);
                    WriteBE64(base, info_ptr + 0x10, ft);
                    WriteBE64(base, info_ptr + 0x18, ft);
                    WriteBE64(base, info_ptr + 0x20, (fsz + 0xFFFu) & ~0xFFFULL);
                    WriteBE64(base, info_ptr + 0x28, fsz);
                    WriteBE32(base, info_ptr + 0x30, is_dir ? 0x10u : 0x80u);
                }
                r[3] = 0;
                return 0;
            }
            r[3] = 0xC0000034u;
            return uint32_t(r[3]);
        }
        case 0x00EE: { // NtQueryInformationFile(Handle, IoStatus, FileInfo, Length, FileInfoClass)
            uint32_t h = uint32_t(r[3]);
            uint32_t io_status = uint32_t(r[4]);
            uint32_t info_ptr = uint32_t(r[5]);
            uint32_t info_len = uint32_t(r[6]);
            uint32_t info_class = uint32_t(r[7]);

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

            if (ValidGuest(info_ptr)) {
                if (info_class == 5 && info_len >= 24) { // FileStandardInformation
                    WriteBE64(base, info_ptr + 0, (gf.size + 0xFFFu) & ~0xFFFULL);
                    WriteBE64(base, info_ptr + 8, gf.size);
                    WriteBE32(base, info_ptr + 16, 1);
                    base[info_ptr + 20] = 0;
                    base[info_ptr + 21] = gf.is_dir ? 1 : 0;
                } else if (info_class == 14 && info_len >= 8) { // FilePositionInformation
                    WriteBE64(base, info_ptr + 0, gf.offset);
                } else if (info_class == 34 && info_len >= 56) { // FileNetworkOpenInformation
                    WriteBE64(base, info_ptr + 0x20, (gf.size + 0xFFFu) & ~0xFFFULL);
                    WriteBE64(base, info_ptr + 0x28, gf.size);
                    WriteBE32(base, info_ptr + 0x30, gf.is_dir ? 0x10u : 0x80u);
                }
            }
            if (ValidGuest(io_status)) {
                WriteBE32(base, io_status, 0);
                WriteBE32(base, io_status + 4, info_len);
            }
            r[3] = 0;
            return 0;
        }
        case 0x00F6: { // NtSetInformationFile
            uint32_t h = uint32_t(r[3]);
            uint32_t io_status = uint32_t(r[4]);
            uint32_t info_ptr = uint32_t(r[5]);
            uint32_t info_class = uint32_t(r[7]);
            if (info_class == 14 && ValidGuest(info_ptr)) { // FilePositionInformation
                uint64_t hi = ReadBE32(base, info_ptr);
                uint64_t lo = ReadBE32(base, info_ptr + 4);
                std::lock_guard<std::mutex> lock(g_hle_mutex);
                auto it = g_open_files.find(h);
                if (it != g_open_files.end()) it->second.offset = (hi << 32) | lo;
            }
            if (ValidGuest(io_status)) {
                WriteBE32(base, io_status, 0);
                WriteBE32(base, io_status + 4, 0);
            }
            r[3] = 0;
            return 0;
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
                    WriteBE32(base, io_status, (got > 0) ? 0u : 0xC0000011u);
                    WriteBE32(base, io_status + 4, got);
                }
                r[3] = (got > 0) ? 0u : 0xC0000011u;
                return uint32_t(r[3]);
            }
            r[3] = 0xC0000011u;
            return uint32_t(r[3]);
        }

        // --- Xenos GPU / Video Driver (Vd*) ---
        case 0x01B1: { // VdEnableRingBufferRPtrWriteBack(Address, BlockSize)
            g_xenos_rptr_wb_addr = uint32_t(r[3]);
            if (ValidGuest(g_xenos_rptr_wb_addr)) {
                WriteBE32(base, g_xenos_rptr_wb_addr, g_xenos_last_wptr);
            }
            LOGI("VdEnableRingBufferRPtrWriteBack -> 0x%08X", g_xenos_rptr_wb_addr);
            r[3] = 0;
            return 0;
        }
        case 0x01B5: { // VdGetGraphicsAsicID
            r[3] = 0x58410000ULL;
            return 0;
        }
        case 0x01B8: { // VdInitializeRingBuffer(RingBase, RingSize)
            g_xenos_ring_base = uint32_t(r[3]);
            g_xenos_ring_size = uint32_t(r[4]);
            LOGI("VdInitializeRingBuffer -> base=0x%08X size=0x%X", g_xenos_ring_base, g_xenos_ring_size);
            r[3] = 0;
            return 0;
        }
        case 0x01BA: // VdIsHSIOTrainingSucceeded
        case 0x01BB: // VdPersistDisplay
        case 0x01C0: { // VdRetrainEDRAM
            r[3] = 1;
            return 0;
        }
        case 0x01BD: { // VdQueryVideoFlags
            r[3] = 0x00000007ULL;
            return 0;
        }
        case 0x01BE: // VdQueryVideoMode
        case 0x01BF: {
            uint32_t mode_ptr = uint32_t(r[3]);
            if (ValidGuest(mode_ptr)) {
                WriteBE32(base, mode_ptr + 0, 1280);
                WriteBE32(base, mode_ptr + 4, 720);
                WriteBE32(base, mode_ptr + 8, 0);
                WriteBE32(base, mode_ptr + 12, 1);
                WriteBE32(base, mode_ptr + 16, 1);
                WriteBE32(base, mode_ptr + 20, 0x42700000u);
                WriteBE32(base, mode_ptr + 24, 1);
            }
            r[3] = 0;
            return 0;
        }
        case 0x01C4: { // VdSetGraphicsInterruptCallback(Callback, UserData)
            g_xenos_gfx_cb = uint32_t(r[3]);
            g_xenos_gfx_ctx = uint32_t(r[4]);
            r[3] = 0;
            return 0;
        }
        case 0x01B0: // VdCallGraphicsNotificationRoutines
        case 0x01B3: // VdGetCurrentDisplayGamma
        case 0x01B4: // VdGetCurrentDisplayInformation
        case 0x01B6: // VdGetSystemCommandBuffer
        case 0x01B7: // VdInitializeEngines
        case 0x01C3: // VdSetDisplayMode
        case 0x01C5: // VdSetSystemCommandBufferGpuIdentifierAddress
        case 0x01C7: { // VdSwap
            if (ValidGuest(g_xenos_rptr_wb_addr)) {
                WriteBE32(base, g_xenos_rptr_wb_addr, g_xenos_last_wptr);
            }
            r[3] = 0;
            return 0;
        }

        // --- XInput / XAM ---
        case 0x0190: // XamInputGetState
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
        case 0x0212: { // XamUserGetSigninState
            r[3] = 1;
            return 0;
        }
        case 0x0214: { // XamUserGetName
            uint32_t buf = uint32_t(r[4]);
            uint32_t len = uint32_t(r[5]);
            if (ValidGuest(buf) && len >= 7) {
                std::memcpy(base + buf, "Geralt", 7);
            }
            r[3] = 0;
            return 0;
        }

        default: {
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
