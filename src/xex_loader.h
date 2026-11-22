#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct PeSectionInfo {
    std::string name;
    uint32_t virtual_address = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_size = 0;
    uint32_t characteristics = 0;
};

struct XexInfo {
    bool loaded = false;
    bool image_unpacked = false;
    uint32_t image_base = 0x82000000;
    uint32_t image_size = 0x02000000;
    uint32_t entry_point = 0x82880808;
    uint32_t pe_data_offset = 0;
    uint32_t unpacked_bytes = 0;
    uint16_t encryption_type = 0;
    uint16_t compression_type = 0;
    std::vector<std::string> imports;
    std::vector<PeSectionInfo> sections;
    std::string active_disc_path;
    uint32_t dzip_count = 0;
    uint64_t disc_total_bytes = 0;
    std::string error_msg;
};

class XexLoader {
public:
    static bool InitGuestMemory4GB();
    static uint8_t* GetGuestMemoryBase();
    static bool IsGuestMemoryMapped();
    static XexInfo ParseAndMapXex(const std::string& xex_path);
    static const XexInfo& GetLastXexInfo();
};
