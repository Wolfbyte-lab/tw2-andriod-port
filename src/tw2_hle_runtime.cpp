#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>
#include <android/log.h>
#include "tw2_vfs.h"
#include "xenos_gpu.h"

#define LOG_TAG "Witcher2HLE"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

extern "C" uint32_t PpcRuntime_SpawnGuestThread(
        uint32_t start_addr, uint32_t start_ctx, uint32_t xapi_startup, uint32_t stack_size, bool suspended) __attribute__((weak));
extern "C" uint32_t PpcRuntime_ResumeGuestThread(uint32_t handle) __attribute__((weak));

namespace {

std::mutex g_hle_mutex;
uint32_t g_virt_heap = 0x88000000u;
uint32_t g_phys_heap = 0xA0000000u;
uint32_t g_next_tls = 1;
uint32_t g_next_handle = 0x00001000u;
std::unordered_map<uint32_t, uint64_t> g_tls_slots;

struct GuestEventObj {
    bool manual_reset;
    bool signaled;
};
std::unordered_map<uint32_t, GuestEventObj> g_events;

uint32_t g_xenos_ring_base = 0;
uint32_t g_xenos_ring_size = 0;
uint32_t g_xenos_rptr_wb_addr = 0;
uint32_t g_xenos_last_wptr = 0;
uint32_t g_xenos_gfx_cb = 0;
uint32_t g_xenos_gfx_ctx = 0;
uint32_t g_timestamp_bundle_addr = 0;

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

inline uint32_t BufBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t BufBE16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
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

void UpdateTimeStampBundle(uint8_t* base) {
    if (!base || !ValidGuest(g_timestamp_bundle_addr)) return;
    uint64_t ft = GetCurrentFileTime100ns();
    uint32_t ms = static_cast<uint32_t>((ft - 0x01D0000000000000ULL) / 10000ULL) + 1000u;
    WriteBE64(base, g_timestamp_bundle_addr + 0, ft);
    WriteBE64(base, g_timestamp_bundle_addr + 8, ft);
    WriteBE32(base, g_timestamp_bundle_addr + 16, ms);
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

std::string FindDefaultXexPath() {
    std::string host;
    uint64_t sz = 0;
    bool is_dir = false;
    if (ResolveGuestHostFile("default.xex", host, sz, is_dir) && !is_dir) {
        return host;
    }
    const char* fallbacks[] = {
        "/storage/emulated/0/Witcher2/default.xex",
        "/sdcard/Witcher2/default.xex",
        "/data/user/0/com.wolfbyte.witcher2/files/default.xex",
    };
    for (const char* p : fallbacks) {
        struct stat st{};
        if (stat(p, &st) == 0 && !S_ISDIR(st.st_mode)) return p;
    }
    return "";
}

uint32_t CreateGuestEvent(bool manual_reset, bool initial_state) {
    std::lock_guard<std::mutex> lock(g_hle_mutex);
    uint32_t h = g_next_handle++;
    g_events[h] = {manual_reset, initial_state};
    return h;
}

} // namespace

extern "C" void HLE_InitRuntimeSubsystem() {
    LOGI("Xbox 360 Kernel / REDengine HLE Subsystem Initialized");
}

extern "C" uint32_t HLE_AllocGuestStack(uint8_t* base, uint32_t size) {
    return AllocVirtual(base, size);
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

extern "C" uint32_t HLE_ResolveXex2Imports(uint8_t* base) {
    if (!base) return 0;
    std::string xex_path = FindDefaultXexPath();
    if (xex_path.empty()) return 0;

    std::ifstream xf(xex_path, std::ios::binary);
    if (!xf.is_open()) return 0;
    std::vector<uint8_t> hdr(0x20000);
    xf.read(reinterpret_cast<char*>(hdr.data()), hdr.size());
    size_t read_sz = static_cast<size_t>(xf.gcount());
    if (read_sz < 0x100 || std::memcmp(hdr.data(), "XEX2", 4) != 0) return 0;

    uint32_t hdr_count = BufBE32(hdr.data() + 20);
    uint32_t imp_offset = 0;
    for (uint32_t i = 0; i < hdr_count; ++i) {
        size_t pos = 24 + size_t(i) * 8;
        if (pos + 8 > read_sz) break;
        uint32_t key = BufBE32(hdr.data() + pos);
        uint32_t val = BufBE32(hdr.data() + pos + 4);
        if (key == 0x000103FFu) {
            imp_offset = val;
            break;
        }
    }
    if (imp_offset == 0 || imp_offset + 12 > read_sz) return 0;

    uint32_t section_size = BufBE32(hdr.data() + imp_offset);
    uint32_t str_tbl_size = BufBE32(hdr.data() + imp_offset + 4);
    uint32_t lib_count = BufBE32(hdr.data() + imp_offset + 8);
    if (imp_offset + section_size > read_sz) {
        hdr.resize(imp_offset + section_size);
        xf.clear();
        xf.seekg(0, std::ios::beg);
        xf.read(reinterpret_cast<char*>(hdr.data()), hdr.size());
        read_sz = static_cast<size_t>(xf.gcount());
    }

    const uint8_t* str_tbl = hdr.data() + imp_offset + 12;
    std::vector<std::string> lib_names;
    size_t sc = 0;
    while (sc < str_tbl_size) {
        while (sc < str_tbl_size && str_tbl[sc] == 0) ++sc;
        if (sc >= str_tbl_size) break;
        std::string name;
        while (sc < str_tbl_size && str_tbl[sc] != 0) {
            name.push_back(static_cast<char>(str_tbl[sc++]));
        }
        lib_names.push_back(ToLowerStr(name));
    }

    size_t blk_cur = imp_offset + 12 + str_tbl_size;
    uint32_t patched_count = 0;
    uint32_t data_sym_cursor = 0x8F100000u;

    for (uint32_t l = 0; l < lib_count; ++l) {
        if (blk_cur + 40 > read_sz) break;
        uint32_t blk_size = BufBE32(hdr.data() + blk_cur);
        uint16_t name_idx = BufBE16(hdr.data() + blk_cur + 36);
        uint16_t rec_count = BufBE16(hdr.data() + blk_cur + 38);

        std::string lname = (name_idx < lib_names.size()) ? lib_names[name_idx] : "xboxkrnl.exe";
        uint32_t lib_id = 0;
        if (lname.find("xam") != std::string::npos) lib_id = 1;
        else if (lname.find("xboxkrnl") == std::string::npos) lib_id = 2;

        for (uint16_t r_i = 0; r_i < rec_count; ++r_i) {
            size_t r_pos = blk_cur + 40 + size_t(r_i) * 4;
            if (r_pos + 4 > read_sz) break;
            uint32_t iat_addr = BufBE32(hdr.data() + r_pos);
            if (!ValidGuest(iat_addr)) continue;

            uint32_t desc = ReadBE32(base, iat_addr);
            uint8_t desc_lib = (desc >> 24) & 0xFFu;
            uint8_t imp_type = (desc >> 16) & 0xFFu;
            uint16_t ordinal = desc & 0xFFFFu;

            // Only patch actual IAT descriptors in .rdata; do NOT overwrite .text thunk instructions (e.g. 0x3D608200 = lis r11)!
            if (desc_lib >= 16u || (imp_type != 0u && imp_type != 1u) || ordinal == 0u) {
                continue;
            }

            if (imp_type == 0) {
                uint32_t sym_addr = data_sym_cursor;
                data_sym_cursor += 0x100u;
                std::memset(base + sym_addr, 0, 0x100u);

                if (lib_id == 0 && ordinal == 0x00ADu) { // KeTimeStampBundle
                    g_timestamp_bundle_addr = sym_addr;
                    UpdateTimeStampBundle(base);
                } else if (lib_id == 0 && ordinal == 0x01B9u) { // VdGpuClockInMHz
                    WriteBE32(base, sym_addr, 500u);
                } else if (lib_id == 0 && ordinal == 0x0156u) { // XboxHardwareInfo
                    WriteBE32(base, sym_addr + 0, 0x20000000u);
                    base[sym_addr + 4] = 6;
                    base[sym_addr + 5] = 0x10;
                } else if (lib_id == 0 && ordinal == 0x0158u) { // XboxKrnlVersion
                    WriteBE16(base, sym_addr + 0, 2);
                    WriteBE16(base, sym_addr + 2, 0);
                    WriteBE16(base, sym_addr + 4, 17559);
                    WriteBE16(base, sym_addr + 6, 0);
                } else if (lib_id == 0 && (ordinal == 0x0019u || ordinal == 0x001Au)) { // ExLoadedCommandLine
                    uint32_t str_addr = sym_addr + 0x20u;
                    std::memcpy(base + str_addr, "default.xex", 12);
                    WriteBE32(base, sym_addr, str_addr);
                } else if (lib_id == 0 && ordinal == 0x0193u) { // XexExecutableModuleHandle
                    uint32_t mod_addr = sym_addr + 0x20u;
                    WriteBE32(base, mod_addr + 0x08, 0x82000000u);
                    WriteBE32(base, mod_addr + 0x0C, 0x82880808u);
                    WriteBE32(base, mod_addr + 0x10, 0x01950000u);
                    WriteBE32(base, sym_addr, mod_addr);
                } else if (lib_id == 0 && (ordinal == 0x01B7u || ordinal == 0x01B8u)) { // VdGlobalDevice
                    uint32_t dev_addr = sym_addr + 0x20u;
                    WriteBE32(base, sym_addr, dev_addr);
                }

                WriteBE32(base, iat_addr, sym_addr);
            } else {
                uint32_t thunk_val = 0xF0000000u | (lib_id << 16) | uint32_t(ordinal);
                WriteBE32(base, iat_addr, thunk_val);
            }
            ++patched_count;
        }

        if (blk_size < 40) break;
        blk_cur += blk_size;
    }

    LOGI("XEX2 Import Resolver: Patched %u IAT slots from %s", patched_count, xex_path.c_str());
    return patched_count;
}

extern "C" uint32_t HLE_DispatchKernelSyscall(uint32_t target, uint64_t* r, uint8_t* base) {
    uint32_t lib_id = (target >> 16) & 0xFFu;
    uint32_t ord = target & 0xFFFFu;

    UpdateTimeStampBundle(base);
    if (base && ValidGuest(g_xenos_rptr_wb_addr)) {
        WriteBE32(base, g_xenos_rptr_wb_addr, g_xenos_last_wptr);
    }

    // --- XAM Imports (lib_id == 1) ---
    if (lib_id == 1) {
        switch (ord) {
            case 0x0190: // XamInputGetCapabilities
            case 0x0191: { // XamInputGetState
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
            case 0x0192: // XamInputSetState
                r[3] = 0;
                return 0;
            case 0x0212: // XamUserGetSigninState
                r[3] = 1;
                return 0;
            case 0x0214: { // XamUserGetName
                uint32_t buf = uint32_t(r[4]);
                uint32_t len = uint32_t(r[5]);
                if (ValidGuest(buf) && len >= 7) std::memcpy(base + buf, "Geralt", 7);
                r[3] = 0;
                return 0;
            }
            case 0x0216: { // XamUserCheckPrivilege
                uint32_t out_ptr = uint32_t(r[5]);
                if (ValidGuest(out_ptr)) WriteBE32(base, out_ptr, 0);
                r[3] = 0;
                return 0;
            }
            case 0x0276: { // XamNotifyCreateListener
                r[3] = 0x00002001u;
                return 0;
            }
            case 0x0277: { // XNotifyGetNext
                r[3] = 0;
                return 0;
            }
            case 0x02B3: { // XamGetSystemVersion
                r[3] = 0x20000000u;
                return 0;
            }
            case 0x02D0: { // XamLoaderGetLaunchDataSize
                r[3] = 0xC0000034u;
                return uint32_t(r[3]);
            }
            default:
                r[3] = 0;
                return 0;
        }
    }

    // --- XBOXKRNL Imports (lib_id == 0) ---
    switch (ord) {
        // Threading & Synchronization
        case 0x000D: { // ExCreateThread
            uint32_t handle_ptr = uint32_t(r[3]);
            uint32_t stack_size = uint32_t(r[4]);
            uint32_t tid_ptr = uint32_t(r[5]);
            uint32_t xapi_startup = uint32_t(r[6]);
            uint32_t start_addr = uint32_t(r[7]);
            uint32_t start_ctx = uint32_t(r[8]);
            uint32_t flags = uint32_t(r[9]);

            static std::atomic<uint32_t> s_tid{2};
            uint32_t tid = s_tid.fetch_add(1);
            uint32_t h = 0x00003000u + tid;
            if (PpcRuntime_SpawnGuestThread && start_addr != 0) {
                h = PpcRuntime_SpawnGuestThread(start_addr, start_ctx, xapi_startup, stack_size, (flags & 1u) != 0);
            }
            if (ValidGuest(handle_ptr)) WriteBE32(base, handle_ptr, h);
            if (ValidGuest(tid_ptr)) WriteBE32(base, tid_ptr, tid);
            LOGI("ExCreateThread -> start=0x%08X ctx=0x%08X h=0x%08X", start_addr, start_ctx, h);
            r[3] = 0;
            return 0;
        }
        case 0x000E: { // ExTerminateThread
            r[3] = 0;
            return 0xDEAD0001u;
        }
        case 0x0109: { // NtResumeThread
            uint32_t h = uint32_t(r[3]);
            uint32_t prev_ptr = uint32_t(r[4]);
            if (PpcRuntime_ResumeGuestThread) PpcRuntime_ResumeGuestThread(h);
            if (ValidGuest(prev_ptr)) WriteBE32(base, prev_ptr, 1);
            r[3] = 0;
            return 0;
        }
        case 0x0111: // NtSuspendThread
            r[3] = 0;
            return 0;
        case 0x005B: { // KeDelayExecutionThread
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            r[3] = 0;
            return 0;
        }
        case 0x011B: { // NtYieldExecution
            std::this_thread::yield();
            r[3] = 0;
            return 0;
        }
        case 0x00E0: { // NtCreateEvent
            uint32_t handle_ptr = uint32_t(r[3]);
            bool manual = (uint32_t(r[5]) == 0);
            bool initial = (uint32_t(r[6]) != 0);
            uint32_t h = CreateGuestEvent(manual, initial);
            if (ValidGuest(handle_ptr)) WriteBE32(base, handle_ptr, h);
            r[3] = 0;
            return 0;
        }
        case 0x00AB: { // KeSetEvent
            uint32_t key = uint32_t(r[3]);
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            auto& ev = g_events[key];
            uint32_t prev = ev.signaled ? 1u : 0u;
            ev.signaled = true;
            r[3] = prev;
            return 0;
        }
        case 0x010C: { // NtSetEvent
            uint32_t h = uint32_t(r[3]);
            uint32_t prev_ptr = uint32_t(r[4]);
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            auto& ev = g_events[h];
            if (ValidGuest(prev_ptr)) WriteBE32(base, prev_ptr, ev.signaled ? 1u : 0u);
            ev.signaled = true;
            r[3] = 0;
            return 0;
        }
        case 0x004D: // KeClearEvent
        case 0x00A7: // KeResetEvent
        case 0x00DE: { // NtClearEvent
            uint32_t key = uint32_t(r[3]);
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            auto& ev = g_events[key];
            uint32_t prev = ev.signaled ? 1u : 0u;
            ev.signaled = false;
            r[3] = (ord == 0x00A7) ? prev : 0u;
            return 0;
        }
        case 0x0093: // KeWaitForSingleObject
        case 0x0115: { // NtWaitForSingleObjectEx
            uint32_t obj = uint32_t(r[3]);
            uint32_t timeout_ptr = (ord == 0x0093) ? uint32_t(r[7]) : uint32_t(r[6]);
            int64_t timeout_val = -100000;
            if (ValidGuest(timeout_ptr)) {
                uint64_t hi = ReadBE32(base, timeout_ptr);
                uint64_t lo = ReadBE32(base, timeout_ptr + 4);
                timeout_val = static_cast<int64_t>((hi << 32) | lo);
            }
            int max_polls = (timeout_val == 0) ? 1 : 25;
            for (int p = 0; p < max_polls; ++p) {
                {
                    std::lock_guard<std::mutex> lock(g_hle_mutex);
                    auto it = g_events.find(obj);
                    if (it == g_events.end()) {
                        r[3] = 0;
                        return 0;
                    }
                    if (it->second.signaled) {
                        if (!it->second.manual_reset) it->second.signaled = false;
                        r[3] = 0;
                        return 0;
                    }
                }
                if (timeout_val == 0) {
                    r[3] = 0x00000102u; // STATUS_TIMEOUT
                    return 0x00000102u;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            r[3] = 0;
            return 0;
        }
        case 0x00E4: // NtCreateMutant
        case 0x00E5: { // NtCreateSemaphore
            uint32_t handle_ptr = uint32_t(r[3]);
            uint32_t h = CreateGuestEvent(true, true);
            if (ValidGuest(handle_ptr)) WriteBE32(base, handle_ptr, h);
            r[3] = 0;
            return 0;
        }
        case 0x0106: // NtReleaseMutant
        case 0x0107: // NtReleaseSemaphore
        case 0x008A: // KeReleaseSemaphore
            r[3] = 0;
            return 0;

        // Memory Management
        case 0x00DC: { // NtAllocateVirtualMemory
            uint32_t base_ptr = uint32_t(r[3]);
            uint32_t size_ptr = uint32_t(r[4]);
            uint32_t req_size = ValidGuest(size_ptr) ? ReadBE32(base, size_ptr) : 0x10000u;
            uint32_t addr = AllocVirtual(base, req_size);
            if (ValidGuest(base_ptr)) WriteBE32(base, base_ptr, addr);
            if (ValidGuest(size_ptr)) WriteBE32(base, size_ptr, (req_size + 0xFFFu) & ~0xFFFu);
            r[3] = (addr != 0) ? 0u : 0xC0000017u;
            return uint32_t(r[3]);
        }
        case 0x00EE: // NtFreeVirtualMemory
        case 0x00F6: // NtProtectVirtualMemory
        case 0x00D0: // MmFreePhysicalMemory
        case 0x00DA: // MmUnmapIoSpace
            r[3] = 0;
            return 0;

        case 0x0102: { // NtQueryVirtualMemory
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
        case 0x00CC: // MmAllocatePhysicalMemory
        case 0x00CD: { // MmAllocatePhysicalMemoryEx
            uint32_t size = uint32_t(r[4]);
            r[3] = AllocPhysical(base, size);
            return 0;
        }
        case 0x00D1: { // MmGetPhysicalAddress
            r[3] = uint32_t(r[3]) & 0x1FFFFFFFu;
            return 0;
        }
        case 0x00D3: { // MmMapIoSpace
            r[3] = uint32_t(r[3]);
            return 0;
        }
        case 0x00D5: { // MmQueryAddressProtect
            r[3] = 0x04;
            return 0;
        }
        case 0x00D6: { // MmQueryAllocationSize
            r[3] = 0x10000;
            return 0;
        }

        // Time & Counters
        case 0x00A1: // KeQuerySystemTime
        case 0x0101: { // NtQuerySystemTime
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
        case 0x006B: { // KeGetCurrentProcessType
            r[3] = 1;
            return 0;
        }

        // TLS & Critical Sections
        case 0x00C0: { // KeTlsAlloc
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            uint32_t slot = g_next_tls++;
            g_tls_slots[slot] = 0;
            r[3] = slot;
            return 0;
        }
        case 0x00C1: // KeTlsFree
            r[3] = 1;
            return 0;
        case 0x00C2: { // KeTlsGetValue
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            r[3] = g_tls_slots[uint32_t(r[3])];
            return 0;
        }
        case 0x00C3: { // KeTlsSetValue
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            g_tls_slots[uint32_t(r[3])] = r[4];
            r[3] = 1;
            return 0;
        }
        case 0x013A: // RtlInitializeCriticalSection
        case 0x013B: { // RtlInitializeCriticalSectionAndSpinCount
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
        case 0x014D: // RtlTryEnterCriticalSection
            r[3] = 1;
            return 0;
        case 0x0130: // RtlEnterCriticalSection
        case 0x013D: // RtlLeaveCriticalSection
            r[3] = 0;
            return 0;

        // String Conversion Helpers
        case 0x013E: { // RtlMultiByteToUnicodeN
            uint32_t dst = uint32_t(r[3]);
            uint32_t max_bytes = uint32_t(r[4]);
            uint32_t res_ptr = uint32_t(r[5]);
            uint32_t src = uint32_t(r[6]);
            uint32_t src_len = uint32_t(r[7]);
            uint32_t count = std::min(max_bytes / 2u, src_len);
            if (ValidGuest(dst) && ValidGuest(src)) {
                for (uint32_t i = 0; i < count; ++i) {
                    WriteBE16(base, dst + i * 2, uint16_t(base[src + i]));
                }
            }
            if (ValidGuest(res_ptr)) WriteBE32(base, res_ptr, count * 2u);
            r[3] = 0;
            return 0;
        }
        case 0x0151: { // RtlUnicodeToMultiByteN
            uint32_t dst = uint32_t(r[3]);
            uint32_t max_bytes = uint32_t(r[4]);
            uint32_t res_ptr = uint32_t(r[5]);
            uint32_t src = uint32_t(r[6]);
            uint32_t src_bytes = uint32_t(r[7]);
            uint32_t count = std::min(max_bytes, src_bytes / 2u);
            if (ValidGuest(dst) && ValidGuest(src)) {
                for (uint32_t i = 0; i < count; ++i) {
                    base[dst + i] = uint8_t(ReadBE16(base, src + i * 2) & 0xFFu);
                }
            }
            if (ValidGuest(res_ptr)) WriteBE32(base, res_ptr, count);
            r[3] = 0;
            return 0;
        }

        // File System & VFS
        case 0x00DF: { // NtClose
            uint32_t h = uint32_t(r[3]);
            std::lock_guard<std::mutex> lock(g_hle_mutex);
            g_open_files.erase(h);
            g_events.erase(h);
            r[3] = 0;
            return 0;
        }
        case 0x00E1: // NtCreateFile
        case 0x00F2: { // NtOpenFile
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
        case 0x00FB: { // NtQueryFullAttributesFile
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
        case 0x00FC: { // NtQueryInformationFile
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
                if (info_class == 5 && info_len >= 24) {
                    WriteBE64(base, info_ptr + 0, (gf.size + 0xFFFu) & ~0xFFFULL);
                    WriteBE64(base, info_ptr + 8, gf.size);
                    WriteBE32(base, info_ptr + 16, 1);
                    base[info_ptr + 20] = 0;
                    base[info_ptr + 21] = gf.is_dir ? 1 : 0;
                } else if (info_class == 14 && info_len >= 8) {
                    WriteBE64(base, info_ptr + 0, gf.offset);
                } else if (info_class == 34 && info_len >= 56) {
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
        case 0x010D: { // NtSetInformationFile
            uint32_t h = uint32_t(r[3]);
            uint32_t io_status = uint32_t(r[4]);
            uint32_t info_ptr = uint32_t(r[5]);
            uint32_t info_class = uint32_t(r[7]);
            if (info_class == 14 && ValidGuest(info_ptr)) {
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
        case 0x0105: { // NtReadFile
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

        // Xenos GPU / Video Driver (Vd*)
        case 0x01B2: { // VdEnableRingBufferRPtrWriteBack
            g_xenos_rptr_wb_addr = uint32_t(r[3]);
            if (ValidGuest(g_xenos_rptr_wb_addr)) {
                WriteBE32(base, g_xenos_rptr_wb_addr, g_xenos_last_wptr);
            }
            LOGI("VdEnableRingBufferRPtrWriteBack -> 0x%08X", g_xenos_rptr_wb_addr);
            r[3] = 0;
            return 0;
        }
        case 0x01B6: { // VdGetGraphicsAsicID
            r[3] = 0x58410000ULL;
            return 0;
        }
        case 0x01BC: { // VdInitializeRingBuffer
            g_xenos_ring_base = uint32_t(r[3]);
            g_xenos_ring_size = uint32_t(r[4]);
            LOGI("VdInitializeRingBuffer -> base=0x%08X size=0x%X", g_xenos_ring_base, g_xenos_ring_size);
            r[3] = 0;
            return 0;
        }
        case 0x01BE: // VdIsHSIOTrainingSucceeded
        case 0x01BF: // VdPersistDisplay
        case 0x01C3: { // VdRetrainEDRAM
            r[3] = 1;
            return 0;
        }
        case 0x01C1: { // VdQueryVideoFlags
            r[3] = 0x00000007ULL;
            return 0;
        }
        case 0x01C2: { // VdQueryVideoMode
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
        case 0x01C7: { // VdSetGraphicsInterruptCallback
            g_xenos_gfx_cb = uint32_t(r[3]);
            g_xenos_gfx_ctx = uint32_t(r[4]);
            r[3] = 0;
            return 0;
        }
        case 0x01CA: { // VdSwap
            if (ValidGuest(g_xenos_rptr_wb_addr)) {
                WriteBE32(base, g_xenos_rptr_wb_addr, g_xenos_last_wptr);
            }
            r[3] = 0;
            return 0;
        }
        default: {
            r[3] = 0;
            return 0;
        }
    }
}
