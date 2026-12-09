#pragma once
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

// One entry per disc-root probe the loader tried, in order, so the HUD can say which path failed
// and why instead of leaving the reader to guess from "NO_PERM".
struct VfsProbe {
    char path[128] = {0};
    bool is_dir = false;
    uint32_t files = 0;
};

class Tw2Vfs {
public:
    static bool MountDiscRoot(const std::string& root_dir);
    static std::string ResolveXboxPath(const std::string& xbox_path);
    static FILE* OpenXboxFile(const std::string& xbox_path, const char* mode);
    static bool FileExists(const std::string& xbox_path);
    static uint64_t GetFileSize(const std::string& xbox_path);
    static const VfsStats& GetStats();
    // Probe bookkeeping for the status overlay.
    static void ClearProbes();
    static const VfsProbe* GetProbes(size_t* count);
    // True when any of the candidate disc roots is a readable directory, regardless of content.
    static bool AnyCandidateRootReadable();
    // The roots the loader probes, in order.
    static const char* const* CandidateRoots(size_t* count);
};
