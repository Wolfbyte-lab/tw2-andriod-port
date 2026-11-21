#include "xex_loader.h"
#include <fstream>
#include <sys/mman.h>
#include <unistd.h>
#include <android/log.h>

#define LOG_TAG "Witcher2XEX"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static uint8_t* g_guest_base = nullptr;
static constexpr size_t GUEST_SPACE_SIZE = 0x100000000ULL; // 4 GB Xbox 360 Address Space

static inline uint32_t ReadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

static inline uint16_t ReadBE16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

bool XexLoader::InitGuestMemory4GB() {
    if (g_guest_base != nullptr) return true;
    void* ptr = mmap(nullptr, GUEST_SPACE_SIZE, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ptr == MAP_FAILED) {
        LOGE("Failed to reserve 4GB virtual address space for PPC guest.");
        return false;
    }
    g_guest_base = static_cast<uint8_t*>(ptr);
    LOGI("Reserved 4GB Xbox 360 virtual address space at %p", g_guest_base);
    return true;
}

uint8_t* XexLoader::GetGuestMemoryBase() {
    return g_guest_base;
}

bool XexLoader::IsGuestMemoryMapped() {
    return g_guest_base != nullptr;
}

XexInfo XexLoader::ParseAndMapXex(const std::string& xex_path) {
    XexInfo info{};
    std::ifstream file(xex_path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        info.error_msg = "Cannot open default.xex";
        return info;
    }

    std::streamsize size = file.tellg();
    if (size < 0x100) {
        info.error_msg = "XEX file too small";
        return info;
    }

    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(buf.data()), size)) {
        info.error_msg = "Read error";
        return info;
    }

    if (ReadBE32(&buf[0]) != 0x58455832) { // "XEX2"
        info.error_msg = "Invalid XEX2 magic";
        return info;
    }

    info.pe_data_offset = ReadBE32(&buf[8]);
    uint32_t security_offset = ReadBE32(&buf[16]);
    uint32_t header_count = ReadBE32(&buf[20]);

    if (security_offset + 8 <= buf.size()) {
        info.image_size = ReadBE32(&buf[security_offset + 4]);
    }

    size_t opt_cursor = 24;
    for (uint32_t i = 0; i < header_count && opt_cursor + 8 <= buf.size(); ++i) {
        uint32_t key = ReadBE32(&buf[opt_cursor]);
        uint32_t val = ReadBE32(&buf[opt_cursor + 4]);
        opt_cursor += 8;

        switch (key) {
            case 0x00010100: // Entry Point
                info.entry_point = val;
                break;
            case 0x00010201: // Image Base Address
                info.image_base = val;
                break;
            case 0x000003FF: // File Format Info (Encryption / Compression)
                if (val + 8 <= buf.size()) {
                    info.encryption_type = ReadBE16(&buf[val + 4]);
                    info.compression_type = ReadBE16(&buf[val + 6]);
                }
                break;
            case 0x000103FF: // Import Libraries
                if (val + 12 <= buf.size()) {
                    uint32_t str_table_size = ReadBE32(&buf[val + 4]);
                    uint32_t lib_count = ReadBE32(&buf[val + 8]);
                    size_t str_pos = val + 12;
                    size_t str_end = std::min(buf.size(), str_pos + static_cast<size_t>(str_table_size));
                    for (uint32_t l = 0; l < lib_count && str_pos < str_end; ++l) {
                        std::string lib_name;
                        while (str_pos < str_end && buf[str_pos] != 0) {
                            lib_name.push_back(static_cast<char>(buf[str_pos++]));
                        }
                        while (str_pos < str_end && buf[str_pos] == 0) {
                            str_pos++;
                        }
                        if (!lib_name.empty()) {
                            info.imports.push_back(lib_name);
                        }
                    }
                }
                break;
            default:
                break;
        }
    }

    if (info.image_base == 0) info.image_base = 0x82000000;
    if (info.image_size == 0) info.image_size = 0x02000000;

    if (InitGuestMemory4GB()) {
        size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        size_t aligned_size = (static_cast<size_t>(info.image_size) + page_size - 1) & ~(page_size - 1);
        mprotect(g_guest_base + info.image_base, aligned_size, PROT_READ | PROT_WRITE);
        LOGI("Committed guest image region: 0x%08X - 0x%08X (%zu bytes)",
             info.image_base, info.image_base + info.image_size, aligned_size);
    }

    info.loaded = true;
    LOGI("XEX2 Parsed: Base=0x%08X Entry=0x%08X Enc=%u Comp=%u Imports=%zu",
         info.image_base, info.entry_point, info.encryption_type, info.compression_type, info.imports.size());
    return info;
}
