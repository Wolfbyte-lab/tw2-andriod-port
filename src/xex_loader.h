#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct XexInfo {
    bool loaded = false;
    uint32_t image_base = 0x82004000;
    uint32_t image_size = 0x02000000;
    uint32_t entry_point = 0x82608068;
    uint32_t pe_data_offset = 0;
    uint16_t encryption_type = 0;
    uint16_t compression_type = 0;
    std::vector<std::string> imports;
    std::string error_msg;
};

class XexLoader {
public:
    static bool InitGuestMemory4GB();
    static uint8_t* GetGuestMemoryBase();
    static bool IsGuestMemoryMapped();
    static XexInfo ParseAndMapXex(const std::string& xex_path);
};
