here#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct VfsStats {
    bool mounted = false;
    std::string root_path;
    uint32_t indexed_files = 0;
    uint32_t dzip_archives = 0;
    uint32_t cache_files = 0;
    uint64_t total_bytes = 0;
    bool pack0_valid = false;
    bool shader_cache_found = false;
    bool pl0_strings_found = false;
};

class Tw2Vfs {
public:
    static bool MountDiscRoot(const std::string& root_dir);
    static std::string ResolveXboxPath(const std::string& xbox_path);
    static FILE* OpenXboxFile(const std::string& xbox_path, const char* mode);
    static bool FileExists(const std::string& xbox_path);
    static uint64_t GetFileSize(const std::string& xbox_path);
    static const VfsStats& GetStats();
};
