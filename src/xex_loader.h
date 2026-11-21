#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct XexInfo {
    bool loaded = false;
    uint32_t image_base = 0;
    uint32_t image_size = 0;
    uint32_t entry_point = 0;
    uint32_t pe_data_offset = 0;
    uint16_t encryption_type = 0; // 0 = None, 1 = Normal (Retail)
    uint16_t compression_type = 0; // 0 = None, 1 = Basic, 2 = LZX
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
