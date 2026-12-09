#include "xex_loader.h"
#include "tw2_vfs.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <android/log.h>
#include "tw2_log.h"

#define LOG_TAG "Witcher2XEX"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) TW2_LOG(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

extern "C" void TW2_Recomp_BootEntry() __attribute__((weak));
extern "C" void HLE_InitRuntimeSubsystem() __attribute__((weak));

static uint8_t* g_guest_base = nullptr;
static constexpr size_t GUEST_SPACE_SIZE = 0x100000000ULL;
static XexInfo g_last_info{};

static inline uint32_t ReadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

static inline uint16_t ReadBE16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}

static inline void WriteBE32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t((v >> 24) & 0xFF);
    p[1] = uint8_t((v >> 16) & 0xFF);
    p[2] = uint8_t((v >> 8) & 0xFF);
    p[3] = uint8_t(v & 0xFF);
}

static inline uint32_t ReadLE32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static inline uint16_t ReadLE16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

namespace {

constexpr uint8_t kXbox360RetailKey[16] = {
    0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3,
    0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91
};

constexpr uint8_t kSBox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

constexpr uint8_t kInvSBox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

constexpr uint8_t kRcon[11] = {
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

inline uint8_t GfMul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1) p ^= a;
        bool hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= 0x1b;
        b >>= 1;
    }
    return p;
}

class Aes128 {
public:
    explicit Aes128(const uint8_t key[16]) {
        for (int i = 0; i < 4; ++i) {
            w_[i] = (uint32_t(key[4 * i]) << 24) |
                    (uint32_t(key[4 * i + 1]) << 16) |
                    (uint32_t(key[4 * i + 2]) << 8) |
                    uint32_t(key[4 * i + 3]);
        }
        for (int i = 4; i < 44; ++i) {
            uint32_t temp = w_[i - 1];
            if (i % 4 == 0) {
                temp = (uint32_t(kSBox[(temp >> 16) & 0xff]) << 24) |
                       (uint32_t(kSBox[(temp >> 8) & 0xff]) << 16) |
                       (uint32_t(kSBox[temp & 0xff]) << 8) |
                       uint32_t(kSBox[(temp >> 24) & 0xff]);
                temp ^= (uint32_t(kRcon[i / 4]) << 24);
            }
            w_[i] = w_[i - 4] ^ temp;
        }
    }

    void DecryptBlock(const uint8_t in[16], uint8_t out[16]) const {
        uint8_t s[16];
        std::memcpy(s, in, 16);

        AddRoundKey(s, 10);
        for (int round = 9; round >= 1; --round) {
            InvShiftRows(s);
            for (int i = 0; i < 16; ++i) s[i] = kInvSBox[s[i]];
            AddRoundKey(s, round);
            InvMixColumns(s);
        }
        InvShiftRows(s);
        for (int i = 0; i < 16; ++i) s[i] = kInvSBox[s[i]];
        AddRoundKey(s, 0);

        std::memcpy(out, s, 16);
    }

    void DecryptCbcInPlace(uint8_t* data, size_t len, uint8_t iv[16]) const {
        uint8_t next_iv[16];
        uint8_t dec[16];
        for (size_t offset = 0; offset + 16 <= len; offset += 16) {
            std::memcpy(next_iv, data + offset, 16);
            DecryptBlock(data + offset, dec);
            for (int i = 0; i < 16; ++i) {
                data[offset + i] = dec[i] ^ iv[i];
            }
            std::memcpy(iv, next_iv, 16);
        }
    }

private:
    uint32_t w_[44]{};

    void AddRoundKey(uint8_t s[16], int round) const {
        for (int c = 0; c < 4; ++c) {
            uint32_t k = w_[round * 4 + c];
            s[4 * c + 0] ^= uint8_t((k >> 24) & 0xff);
            s[4 * c + 1] ^= uint8_t((k >> 16) & 0xff);
            s[4 * c + 2] ^= uint8_t((k >> 8) & 0xff);
            s[4 * c + 3] ^= uint8_t(k & 0xff);
        }
    }

    static void InvShiftRows(uint8_t s[16]) {
        uint8_t t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
    }

    static void InvMixColumns(uint8_t s[16]) {
        for (int c = 0; c < 4; ++c) {
            uint8_t a0 = s[4 * c + 0], a1 = s[4 * c + 1], a2 = s[4 * c + 2], a3 = s[4 * c + 3];
            s[4 * c + 0] = GfMul(0x0e, a0) ^ GfMul(0x0b, a1) ^ GfMul(0x0d, a2) ^ GfMul(0x09, a3);
            s[4 * c + 1] = GfMul(0x09, a0) ^ GfMul(0x0e, a1) ^ GfMul(0x0b, a2) ^ GfMul(0x0d, a3);
            s[4 * c + 2] = GfMul(0x0d, a0) ^ GfMul(0x09, a1) ^ GfMul(0x0e, a2) ^ GfMul(0x0b, a3);
            s[4 * c + 3] = GfMul(0x0b, a0) ^ GfMul(0x0d, a1) ^ GfMul(0x09, a2) ^ GfMul(0x0e, a3);
        }
    }
};

void ParsePeSectionsFromGuest(uint8_t* image_ptr, uint32_t max_size, XexInfo& info) {
    if (max_size < 0x100) return;
    if (image_ptr[0] != 'M' || image_ptr[1] != 'Z') return;

    uint32_t e_lfanew = ReadLE32(image_ptr + 0x3C);
    if (e_lfanew + 0x18 > max_size) return;
    if (ReadLE32(image_ptr + e_lfanew) != 0x00004550) return;

    uint16_t num_sections = ReadLE16(image_ptr + e_lfanew + 6);
    uint16_t opt_hdr_size = ReadLE16(image_ptr + e_lfanew + 20);
    size_t sec_table = static_cast<size_t>(e_lfanew) + 24 + opt_hdr_size;

    info.sections.clear();
    for (uint16_t i = 0; i < num_sections && sec_table + 40 <= max_size; ++i) {
        char sec_name[9] = {0};
        std::memcpy(sec_name, image_ptr + sec_table, 8);
        PeSectionInfo sec{};
        sec.name = sec_name;
        sec.virtual_size = ReadLE32(image_ptr + sec_table + 8);
        sec.virtual_address = ReadLE32(image_ptr + sec_table + 12);
        sec.raw_size = ReadLE32(image_ptr + sec_table + 16);
        sec.characteristics = ReadLE32(image_ptr + sec_table + 36);
        info.sections.push_back(sec);
        sec_table += 40;
    }
}

void PatchXexImportsInGuest(const std::vector<uint8_t>& buf, uint32_t import_hdr_offset, uint8_t* guest_base, uint32_t image_base, uint32_t image_limit) {
    if (!guest_base || import_hdr_offset == 0 || import_hdr_offset + 12 > buf.size()) return;

    uint32_t total_size = ReadBE32(&buf[import_hdr_offset]);
    uint32_t str_table_size = ReadBE32(&buf[import_hdr_offset + 4]);
    uint32_t lib_count = ReadBE32(&buf[import_hdr_offset + 8]);

    size_t str_start = static_cast<size_t>(import_hdr_offset) + 12;
    size_t str_end = std::min(buf.size(), str_start + static_cast<size_t>(str_table_size));
    std::vector<std::string> lib_names;
    size_t pos = str_start;
    while (pos < str_end && lib_names.size() < lib_count) {
        std::string s;
        while (pos < str_end && buf[pos] != 0) s.push_back(char(buf[pos++]));
        while (pos < str_end && buf[pos] == 0) pos++;
        if (!s.empty()) lib_names.push_back(s);
    }

    size_t cursor = str_end;
    size_t hdr_end = std::min(buf.size(), static_cast<size_t>(import_hdr_offset) + total_size);
    uint32_t patched_count = 0;
    uint32_t code_thunk_count = 0;  // tw2de: patched as a lis/ori/mtctr/bctr stub
    uint32_t data_slot_count = 0;   // tw2de: patched by writing the HLE vector over the slot

    for (uint32_t l = 0; l < lib_count && cursor + 40 <= hdr_end; ++l) {
        uint32_t blk_size = ReadBE32(&buf[cursor]);
        uint16_t name_idx = ReadBE16(&buf[cursor + 36]);
        uint16_t rec_count = ReadBE16(&buf[cursor + 38]);

        uint32_t lib_id = 3;
        if (name_idx < lib_names.size()) {
            const std::string& nm = lib_names[name_idx];
            if (nm.find("xboxkrnl") != std::string::npos) lib_id = 0;
            else if (nm.find("xam") != std::string::npos) lib_id = 1;
            else if (nm.find("xbdm") != std::string::npos) lib_id = 2;
        }

        size_t rec_pos = cursor + 40;
        for (uint16_t r = 0; r < rec_count && rec_pos + 4 <= hdr_end; ++r) {
            uint32_t guest_addr = ReadBE32(&buf[rec_pos]);
            rec_pos += 4;

            if (guest_addr >= image_base && guest_addr + 16 <= image_limit) {
                uint8_t* target_ptr = guest_base + guest_addr;
                uint32_t existing = ReadBE32(target_ptr);
                uint32_t ordinal = existing & 0xFFFFu;
                uint32_t hle_addr = 0x8F800000u | (lib_id << 16) | ordinal;

                // If existing instruction starts with `lis r11, ...` (opcode 15, rd=11 -> 0x3D60xxxx), it's a code thunk stub
                // tw2de (2026-12-08): any addis/lis starts a stub, whatever register it loads. Matching only
                // `lis r11` reported 0 code thunks and 473 data slots on this image, so every stub was treated as data
                // and had a pointer written over its instructions.
                if (((existing >> 26) & 0x3Fu) == 15u) {
                    WriteBE32(target_ptr + 0, 0x3D800000u | ((hle_addr >> 16) & 0xFFFFu)); // lis r12, hi
                    WriteBE32(target_ptr + 4, 0x618C0000u | (hle_addr & 0xFFFFu));         // ori r12, r12, lo
                    WriteBE32(target_ptr + 8, 0x7D8903A6u);                                 // mtctr r12
                    WriteBE32(target_ptr + 12, 0x4E800420u);                                // bctr
                    ++code_thunk_count;
                } else {
                    // IAT data slot: write resolved HLE syscall vector directly
                    WriteBE32(target_ptr, hle_addr);
                    ++data_slot_count;
                }
                patched_count++;
            }
        }
        if (blk_size < 40) break;
        cursor += blk_size;
    }

    // tw2de (2026-12-08): which shape each import took. A slot whose first word is not a `lis r11` stub is treated as
    // data and gets a pointer written over it; if such a slot is really code, that write turns it into a self-loop, and
    // the guest then calls one address from that same address forever.
    LOGI("Patched %u XEX2 import thunks/IAT entries into HLE dispatch table (%u code thunks, %u data slots)",
         patched_count, code_thunk_count, data_slot_count);
}

} // namespace

bool XexLoader::InitGuestMemory4GB() {
    if (g_guest_base != nullptr) return true;
    void* ptr = mmap(nullptr, GUEST_SPACE_SIZE, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ptr == MAP_FAILED) {
        LOGE("Failed to reserve 4GB virtual address space for PPC guest.");
        return false;
    }
    g_guest_base = static_cast<uint8_t*>(ptr);

    mprotect(g_guest_base + 0x00000000ULL, 0x90000000ULL, PROT_READ | PROT_WRITE);
    mprotect(g_guest_base + 0xA0000000ULL, 0x40000000ULL, PROT_READ | PROT_WRITE);
    return true;
}

uint8_t* XexLoader::GetGuestMemoryBase() {
    return g_guest_base;
}

bool XexLoader::IsGuestMemoryMapped() {
    return g_guest_base != nullptr;
}

const XexInfo& XexLoader::GetLastXexInfo() {
    return g_last_info;
}

XexInfo XexLoader::ParseAndMapXex(const std::string& xex_path) {
    XexInfo info{};
    std::string target_xex = xex_path;
    std::ifstream file(target_xex, std::ios::binary | std::ios::ate);

    if (!file.is_open()) {
        const char* fallback_xex[] = {
            "/storage/emulated/0/Download/1/Witcher2/default.xex",
            "/sdcard/Download/1/Witcher2/default.xex"
        };
        for (const char* fb : fallback_xex) {
            file.open(fb, std::ios::binary | std::ios::ate);
            if (file.is_open()) {
                target_xex = fb;
                break;
            }
        }
    }

    if (!file.is_open()) {
        info.error_msg = "Cannot open default.xex";
        g_last_info = info;
        return info;
    }

    std::streamsize size = file.tellg();
    if (size < 0x100) {
        info.error_msg = "XEX file too small";
        g_last_info = info;
        return info;
    }

    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(buf.data()), size)) {
        info.error_msg = "Read error";
        g_last_info = info;
        return info;
    }

    if (ReadBE32(&buf[0]) != 0x58455832) {
        info.error_msg = "Invalid XEX2 magic";
        g_last_info = info;
        return info;
    }

    info.pe_data_offset = ReadBE32(&buf[8]);
    uint32_t security_offset = ReadBE32(&buf[16]);
    uint32_t header_count = ReadBE32(&buf[20]);

    if (security_offset + 8 <= buf.size()) {
        info.image_size = ReadBE32(&buf[security_offset + 4]);
    }

    uint32_t file_format_offset = 0;
    uint32_t import_libs_offset = 0;
    size_t opt_cursor = 24;
    for (uint32_t i = 0; i < header_count && opt_cursor + 8 <= buf.size(); ++i) {
        uint32_t key = ReadBE32(&buf[opt_cursor]);
        uint32_t val = ReadBE32(&buf[opt_cursor + 4]);
        opt_cursor += 8;

        switch (key) {
            case 0x00010100:
                info.entry_point = val;
                break;
            case 0x00010201:
                info.image_base = val;
                break;
            case 0x000003FF:
                file_format_offset = val;
                if (val + 8 <= buf.size()) {
                    info.encryption_type = ReadBE16(&buf[val + 4]);
                    info.compression_type = ReadBE16(&buf[val + 6]);
                }
                break;
            case 0x000103FF:
                import_libs_offset = val;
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
    if (info.entry_point == 0) info.entry_point = 0x82880808;
    if (info.image_size == 0) info.image_size = 0x02000000;

    if (InitGuestMemory4GB()) {
        size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        size_t aligned_size = (static_cast<size_t>(info.image_size) + page_size - 1) & ~(page_size - 1);
        uint8_t* guest_img = g_guest_base + info.image_base;
        mprotect(guest_img, aligned_size, PROT_READ | PROT_WRITE);

        uint8_t session_key[16] = {0};
        bool has_key = false;
        if (info.encryption_type == 1 && security_offset + 0x160 <= buf.size()) {
            Aes128 master_aes(kXbox360RetailKey);
            master_aes.DecryptBlock(&buf[security_offset + 0x150], session_key);
            has_key = true;
        }

        if (info.compression_type == 1 && file_format_offset + 8 <= buf.size() && info.pe_data_offset < buf.size()) {
            uint32_t fmt_info_size = ReadBE32(&buf[file_format_offset]);
            size_t block_cursor = static_cast<size_t>(file_format_offset) + 8;
            size_t block_end = std::min(buf.size(), static_cast<size_t>(file_format_offset) + fmt_info_size);
            size_t src_cursor = info.pe_data_offset;
            size_t dst_cursor = 0;

            uint8_t cbc_iv[16] = {0};
            Aes128 session_aes(session_key);

            while (block_cursor + 8 <= block_end) {
                uint32_t data_sz = ReadBE32(&buf[block_cursor]);
                uint32_t zero_sz = ReadBE32(&buf[block_cursor + 4]);
                block_cursor += 8;

                if (data_sz > 0 && src_cursor + data_sz <= buf.size() && dst_cursor + data_sz <= aligned_size) {
                    std::memcpy(guest_img + dst_cursor, &buf[src_cursor], data_sz);
                    if (has_key) {
                        session_aes.DecryptCbcInPlace(guest_img + dst_cursor, data_sz & ~0x0Fu, cbc_iv);
                    }
                    src_cursor += data_sz;
                    dst_cursor += data_sz;
                }
                if (zero_sz > 0 && dst_cursor + zero_sz <= aligned_size) {
                    std::memset(guest_img + dst_cursor, 0, zero_sz);
                    dst_cursor += zero_sz;
                }
            }

            info.unpacked_bytes = static_cast<uint32_t>(dst_cursor);
            ParsePeSectionsFromGuest(guest_img, info.unpacked_bytes, info);
            info.image_unpacked = !info.sections.empty();
            PatchXexImportsInGuest(buf, import_libs_offset, g_guest_base, info.image_base, info.image_base + info.unpacked_bytes);
            LOGI("PE Image Unpacked: %u bytes | Sections: %zu", info.unpacked_bytes, info.sections.size());
        }
    }

    Tw2Vfs::ClearProbes();
    const char* candidate_roots[] = {
        "/storage/emulated/0/Download/1/Witcher2",
        "/sdcard/Download/1/Witcher2",
        "/storage/emulated/0/Witcher2",
        "/storage/emulated/0/Download/Witcher2"
    };
    for (const char* root : candidate_roots) {
        if (Tw2Vfs::MountDiscRoot(root)) {
            const auto& vfs = Tw2Vfs::GetStats();
            info.active_disc_path = vfs.root_path;
            info.dzip_count = vfs.dzip_archives;
            info.disc_total_bytes = vfs.total_bytes;
            break;
        }
    }

    if (HLE_InitRuntimeSubsystem) {
        HLE_InitRuntimeSubsystem();
    }

    info.loaded = true;
    g_last_info = info;

    if (TW2_Recomp_BootEntry) {
        TW2_Recomp_BootEntry();
    }

    return info;
}
