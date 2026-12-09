#include "tw2_vfs.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>
#include <android/log.h>
#include "tw2_log.h"

#define LOG_TAG "Witcher2VFS"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) TW2_LOG(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

VfsStats g_stats{};
std::unordered_map<std::string, std::string> g_lower_to_real_path;
std::vector<VfsProbe> g_probes;

const char* const kCandidateRoots[] = {
    "/storage/emulated/0/Download/1/Witcher2",
    "/sdcard/Download/1/Witcher2",
    "/storage/emulated/0/Witcher2",
    "/storage/emulated/0/Download/Witcher2",
};

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string NormalizeRelativeXboxPath(const std::string& raw) {
    std::string p = raw;
    std::replace(p.begin(), p.end(), '\\', '/');

    const char* prefixes[] = {
        "game:/", "d:/", "dvd:/", "hdd:/", "update:/", "cache:/"
    };
    std::string lower = ToLowerAscii(p);
    for (const char* pref : prefixes) {
        size_t len = std::strlen(pref);
        if (lower.compare(0, len, pref) == 0) {
            p = p.substr(len);
            break;
        }
    }
    while (!p.empty() && p.front() == '/') {
        p.erase(p.begin());
    }
    return ToLowerAscii(p);
}

void IndexDirectoryRecursive(const std::string& base_root, const std::string& rel_prefix) {
    std::string current_dir = rel_prefix.empty() ? base_root : (base_root + "/" + rel_prefix);
    DIR* dir = opendir(current_dir.c_str());
    if (!dir) return;

    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string name(ent->d_name);
        std::string rel = rel_prefix.empty() ? name : (rel_prefix + "/" + name);
        std::string full = base_root + "/" + rel;

        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            IndexDirectoryRecursive(base_root, rel);
        } else if (S_ISREG(st.st_mode)) {
            std::string key = ToLowerAscii(rel);
            g_lower_to_real_path[key] = full;
            g_stats.indexed_files++;
            g_stats.total_bytes += static_cast<uint64_t>(st.st_size);

            if (key.size() >= 5 && key.substr(key.size() - 5) == ".dzip") {
                g_stats.dzip_archives++;
            } else if (key.size() >= 6 && key.substr(key.size() - 6) == ".cache") {
                g_stats.cache_files++;
            }
            if (key == "data/shader.cache") g_stats.shader_cache_found = true;
            if (key == "data/pl0.w2strings") g_stats.pl0_strings_found = true;
        }
    }
    closedir(dir);
}

bool VerifyDzipHeader(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t hdr[8] = {0};
    size_t n = std::fread(hdr, 1, 8, f);
    std::fclose(f);
    if (n < 4) return false;
    return (hdr[0] == 'D' && hdr[1] == 'Z' && hdr[2] == 'I' && hdr[3] == 'P') ||
           (hdr[0] == 'P' && hdr[1] == 'I' && hdr[2] == 'Z' && hdr[3] == 'D');
}

} // namespace

bool Tw2Vfs::MountDiscRoot(const std::string& root_dir) {
    g_stats = VfsStats{};
    g_lower_to_real_path.clear();

    struct stat st{};
    const bool is_dir = (stat(root_dir.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
    if (!is_dir) {
        LOGW("VFS mount path unavailable: %s", root_dir.c_str());
        if (g_probes.size() < 8) {
            VfsProbe probe{};
            std::snprintf(probe.path, sizeof(probe.path), "%s", root_dir.c_str());
            probe.is_dir = false;
            probe.files = 0;
            g_probes.push_back(probe);
        }
        return false;
    }

    g_stats.root_path = root_dir;
    IndexDirectoryRecursive(root_dir, "");

    auto it = g_lower_to_real_path.find("data/pack0.dzip");
    if (it != g_lower_to_real_path.end()) {
        g_stats.pack0_valid = VerifyDzipHeader(it->second);
    }

    g_stats.mounted = (g_stats.indexed_files > 0);
    if (g_probes.size() < 8) {
        VfsProbe probe{};
        std::snprintf(probe.path, sizeof(probe.path), "%s", root_dir.c_str());
        probe.is_dir = true;
        probe.files = g_stats.indexed_files;
        g_probes.push_back(probe);
    }
    LOGI("VFS Mounted: %s | Files=%u | DZIP=%u | Cache=%u | Pack0Valid=%d",
         root_dir.c_str(), g_stats.indexed_files, g_stats.dzip_archives,
         g_stats.cache_files, (int)g_stats.pack0_valid);
    return g_stats.mounted;
}

std::string Tw2Vfs::ResolveXboxPath(const std::string& xbox_path) {
    std::string key = NormalizeRelativeXboxPath(xbox_path);
    auto it = g_lower_to_real_path.find(key);
    if (it != g_lower_to_real_path.end()) {
        return it->second;
    }
    return g_stats.root_path + "/" + key;
}

FILE* Tw2Vfs::OpenXboxFile(const std::string& xbox_path, const char* mode) {
    std::string host_path = ResolveXboxPath(xbox_path);
    return std::fopen(host_path.c_str(), mode);
}

bool Tw2Vfs::FileExists(const std::string& xbox_path) {
    std::string key = NormalizeRelativeXboxPath(xbox_path);
    return g_lower_to_real_path.find(key) != g_lower_to_real_path.end();
}

uint64_t Tw2Vfs::GetFileSize(const std::string& xbox_path) {
    std::string host_path = ResolveXboxPath(xbox_path);
    struct stat st{};
    if (stat(host_path.c_str(), &st) != 0) return 0;
    return static_cast<uint64_t>(st.st_size);
}

void Tw2Vfs::ClearProbes() { g_probes.clear(); }

const VfsProbe* Tw2Vfs::GetProbes(size_t* count) {
    if (count) *count = g_probes.size();
    return g_probes.data();
}

bool Tw2Vfs::AnyCandidateRootReadable() {
    for (const char* root : kCandidateRoots) {
        struct stat st{};
        if (stat(root, &st) == 0 && S_ISDIR(st.st_mode)) return true;
    }
    return false;
}

const char* const* Tw2Vfs::CandidateRoots(size_t* count) {
    if (count) *count = sizeof(kCandidateRoots) / sizeof(kCandidateRoots[0]);
    return kCandidateRoots;
}

const VfsStats& Tw2Vfs::GetStats() {
    return g_stats;
}
