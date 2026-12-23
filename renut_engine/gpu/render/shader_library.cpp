/**
 * @file    gpu/render/shader_library.cpp
 */
#include "renut_engine/gpu/render/shader_library.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
REXCVAR_DECLARE(bool, log_diagnostics);  // tw2de (2026-10-25): sdk/src/system/xobject.cpp
#include <smolv.h>
#include <xxhash.h>
#include <zstd.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"
#if defined(PLUME_DEKO3D)
#include "renut_engine/gpu/tw2de_renut_deko3d.h"  // tw2de (2026-10-17): the deko3d back end's GLSL package
#endif
#if defined(RENUT_SHADER_STORE)
#include "renut_engine/gpu/nx_shaders/shader_store.h"  // tw2de (2026-10-21): the shaders the console translated
#include "renut_engine/gpu/nx_shaders/spirv_container.h"  // tw2de (2026-12-17): the store's SPIR-V payload is packed
#include "renut_engine/gpu/nx_shaders/glsl_spirv.h"  // tw2de (2026-12-17): a GLSL payload compiles on the device
#include "renut_engine/gpu/nx_shaders/container_cache.h"  // tw2de (2026-10-23)
#include "renut_engine/gpu/nx_shaders/xenos_glsl.h"
#endif

extern "C" void TW2_PortLog(const char *msg);  // src/tw2_log.h

REXCVAR_DEFINE_STRING(renut_shader_capture_dir, "shader_capture", "Nuts&Bolts/Graphics",
                      "Where shaders missing from the shader cache are written; the next build "
                      "recompiles them into the cache");

namespace renut::gpu {

namespace {

// Batch 7 (audit I): compile-progress counters. There is no compile notice on Android
// (compile_notice is Switch/deko3d-only, the prepass is never started), so the first
// run after a translator-tag change is black + HUD for minutes with nothing naming it.
// Log-only: milestones at 1/8/32/128/... per counter (capped, ~12 lines worst case)
// plus the HUD line fed by TW2_ShaderCompileCounts below.
std::atomic<uint64_t> g_shaders_translated{0};
std::atomic<uint64_t> g_shaders_glsl_compiled{0};
std::atomic<uint64_t> g_shaders_failed{0};

void NoteShaderCompileMilestone(const char* what, uint64_t n) {
  const bool milestone = n == 1 || (n >= 8 && (n & (n - 1)) == 0);
  if (!milestone)
    return;
  char line[224];
  std::snprintf(line, sizeof(line),
                "shader compile progress: %s %llu so far (translated %llu, glsl-compiled %llu, "
                "failed %llu; first run after a translator change compiles on the render thread)",
                what, static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(g_shaders_translated.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_shaders_glsl_compiled.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_shaders_failed.load(std::memory_order_relaxed)));
  TW2_PortLog(line);
}

struct DecompressedCache {
  std::once_flag once;
  std::vector<uint8_t> bytes;
};

DecompressedCache g_spirv;
#if defined(_WIN32)
DecompressedCache g_dxil;
#endif
std::atomic<uint64_t> g_decompressed_bytes{0};  // ShaderCacheHostBytes

const uint8_t *Decompress(DecompressedCache &cache, const uint8_t *compressed,
                          size_t compressed_size, size_t decompressed_size, const char *name) {
  std::call_once(cache.once, [&] {
    cache.bytes.resize(decompressed_size);
    const size_t n = ZSTD_decompress(cache.bytes.data(), decompressed_size, compressed,
                                     compressed_size);
    if (ZSTD_isError(n) || n != decompressed_size) {
      RGPU_ERROR("{} shader cache decompression failed", name);
      cache.bytes.clear();
      cache.bytes.shrink_to_fit();
    }
    g_decompressed_bytes.fetch_add(cache.bytes.capacity(), std::memory_order_relaxed);
  });
  return cache.bytes.empty() ? nullptr : cache.bytes.data();
}

std::mutex g_capture_mutex;
std::unordered_set<uint64_t> g_captured;  // CaptureMissingShader

#if defined(RENUT_SHADER_STORE)
// Batch 8 (audit K M2): ~5 fsyncs per retranslated shader (container dat+idx, store
// dat+idx+.idx.end) serialised into guest loading on the cold run. The in-memory indexes
// serve Find before any sync, so batching changes nothing in-run: sync every 32 captured
// shaders or 2 s, whichever first, plus FlushShaderCaptureSync at the first scan-out.
// Loss window on a kill: at most 31 shaders retranslated next run.
std::mutex g_capture_sync_mutex;
uint64_t g_capture_unsynced = 0;   // shaders captured since the last sync
bool g_capture_pending = false;    // anything (container or store) not yet synced
int64_t g_capture_last_sync_ms = 0;
uint64_t g_capture_syncs = 0;

int64_t CaptureSteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// g_capture_sync_mutex held.
void SyncCaptureLocked(const char *why) {
  auto &cache = renut::nxs::ContainerCache::Get();
  if (cache.IsOpen())
    cache.Sync();
  renut::nxs::ShaderStore::Get().Sync();
  ++g_capture_syncs;
  if (g_capture_syncs <= 8) {
    char line[192];
    std::snprintf(line, sizeof(line), "shader capture sync: %llu shaders flushed (%s, sync %llu)",
                  static_cast<unsigned long long>(g_capture_unsynced), why,
                  static_cast<unsigned long long>(g_capture_syncs));
    TW2_PortLog(line);
  }
  g_capture_unsynced = 0;
  g_capture_pending = false;
  g_capture_last_sync_ms = CaptureSteadyMs();
}

void MarkCapturePending() {
  std::lock_guard lock(g_capture_sync_mutex);
  g_capture_pending = true;
  if (!g_capture_last_sync_ms)
    g_capture_last_sync_ms = CaptureSteadyMs();
}

// One shader captured into the store: count it, sync on the batch gate.
void NoteCapturedShader() {
  std::lock_guard lock(g_capture_sync_mutex);
  g_capture_pending = true;
  ++g_capture_unsynced;
  const int64_t now = CaptureSteadyMs();
  if (!g_capture_last_sync_ms)
    g_capture_last_sync_ms = now;
  if (g_capture_unsynced >= 32)
    SyncCaptureLocked("32-shader batch");
  else if (now - g_capture_last_sync_ms >= 2000)
    SyncCaptureLocked("2 s batch");
}
#endif  // RENUT_SHADER_STORE

} // namespace

} // namespace renut::gpu

#if defined(RENUT_SHADER_CACHE_FILE)
ShaderCacheEntry *g_shaderCacheEntries = nullptr;
size_t g_shaderCacheEntryCount = 0;
ShaderVertexInput *g_shaderVertexInputs = nullptr;
ShaderLiteral *g_shaderLiterals = nullptr;
uint32_t g_shaderCacheLayout = 0;
const uint8_t *g_compressedDxilCache = nullptr;
size_t g_dxilCacheCompressedSize = 0;
size_t g_dxilCacheDecompressedSize = 0;
const uint8_t *g_compressedSpirvCache = nullptr;
size_t g_spirvCacheCompressedSize = 0;
size_t g_spirvCacheDecompressedSize = 0;

REXCVAR_DEFINE_STRING(renut_shader_cache_file, "renut_shaders.bin", "Nuts&Bolts/Graphics",
                      "tw2de: the shader cache (next to the executable unless absolute), made by the build "
                      "(tools/renut_shader_pack.cpp)");

namespace {
std::vector<uint8_t> g_pack;  // the whole file; the globals point into it
}  // namespace

bool LoadShaderCacheFile() {
  static std::once_flag once;
  static bool loaded = false;
  std::call_once(once, [] {
    const std::filesystem::path path =
        tw2de::renut_gpu::ShaderDataPath(REXCVAR_GET(renut_shader_cache_file));
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
      RGPU_ERROR("Shader cache {} not found: every shader is missing (put the build's renut_shaders.bin next to "
                 "the executable)", path.string());
      return;
    }
    const std::streamsize size = in.tellg();
    in.seekg(0);
    // 8-byte aligned storage for the entries' 64-bit hashes.
    g_pack.resize(size_t(size) + 8);
    const size_t base = (8 - (reinterpret_cast<uintptr_t>(g_pack.data()) & 7)) & 7;
    uint8_t *const data = g_pack.data() + base;
    if (!in.read(reinterpret_cast<char *>(data), size) || size_t(size) < sizeof(ShaderPackHeader)) {
      RGPU_ERROR("Shader cache {}: could not be read", path.string());
      return;
    }
    ShaderPackHeader h;
    std::memcpy(&h, data, sizeof(h));
    if (std::memcmp(h.magic, "RNSHPAK1", 8) != 0 || h.entrySize != sizeof(ShaderCacheEntry) ||
        h.vertexInputSize != sizeof(ShaderVertexInput) || h.literalSize != sizeof(ShaderLiteral)) {
      RGPU_ERROR("Shader cache {}: not a shader pack of this renderer", path.string());
      return;
    }
    size_t at = (sizeof(h) + 7) & ~size_t(7);
    auto take = [&](size_t bytes) -> uint8_t * {
      if (at + bytes > size_t(size))
        return nullptr;
      uint8_t *p = data + at;
      at = (at + bytes + 7) & ~size_t(7);
      return p;
    };
    auto *entries = take(size_t(h.entryCount) * sizeof(ShaderCacheEntry));
    auto *inputs = take(size_t(h.vertexInputCount) * sizeof(ShaderVertexInput));
    auto *literals = take(size_t(h.literalCount) * sizeof(ShaderLiteral));
    auto *dxil = take(size_t(h.dxilCompressedSize));
    auto *spirv = take(size_t(h.spirvCompressedSize));
    if (!entries || !inputs || !literals || !dxil || !spirv) {
      RGPU_ERROR("Shader cache {}: truncated", path.string());
      return;
    }
    g_shaderCacheEntries = reinterpret_cast<ShaderCacheEntry *>(entries);
    g_shaderCacheEntryCount = h.entryCount;
    g_shaderVertexInputs = reinterpret_cast<ShaderVertexInput *>(inputs);
    g_shaderLiterals = reinterpret_cast<ShaderLiteral *>(literals);
    g_compressedDxilCache = dxil;
    g_dxilCacheCompressedSize = size_t(h.dxilCompressedSize);
    g_dxilCacheDecompressedSize = size_t(h.dxilDecompressedSize);
    g_compressedSpirvCache = spirv;
    g_spirvCacheCompressedSize = size_t(h.spirvCompressedSize);
    g_spirvCacheDecompressedSize = size_t(h.spirvDecompressedSize);
    g_shaderCacheLayout = h.layout;
    loaded = true;
    RGPU_INFO("Shader cache {}: {} shaders, {:.1f} MB", path.string(), h.entryCount, double(size) / (1 << 20));
  });
  return loaded;
}
#endif

#if defined(RENUT_SHADER_STORE)
// tw2de (2026-10-21): the Switch reads its shaders from the store (nx_shaders/shader_store.h): the pre-pass fills
// it from the game files before the game starts, and CaptureMissingShader translates the ones the game creates at run
// time into it. No shader of the game is in the release.
ShaderCacheEntry *g_shaderCacheEntries = nullptr;
size_t g_shaderCacheEntryCount = 0;
ShaderVertexInput *g_shaderVertexInputs = nullptr;
ShaderLiteral *g_shaderLiterals = nullptr;
uint32_t g_shaderCacheLayout = 0;
// No DXIL or SPIR-V on the Switch (deko3d takes the store's GLSL).
const uint8_t *g_compressedDxilCache = nullptr;
size_t g_dxilCacheCompressedSize = 0;
size_t g_dxilCacheDecompressedSize = 0;
const uint8_t *g_compressedSpirvCache = nullptr;
size_t g_spirvCacheCompressedSize = 0;
size_t g_spirvCacheDecompressedSize = 0;

bool LoadShaderCacheFile() {
  static std::once_flag once;
  static bool loaded = false;
  std::call_once(once, [] {
    auto &store = renut::nxs::ShaderStore::Get();
    const std::string path = tw2de::renut_gpu::ShaderDataPath("tw2de_shaders.bin").string();
    if (!store.Open(path)) {
      RGPU_ERROR("Shader store {} cannot be opened: every shader is missing", path);
      return;
    }
    g_shaderVertexInputs = const_cast<ShaderVertexInput *>(store.VertexInputs());
    g_shaderLiterals = const_cast<ShaderLiteral *>(store.Literals());
    g_shaderCacheEntryCount = store.Count();
    g_shaderCacheLayout = kShaderCacheLayout;
    loaded = true;
    if (REXCVAR_GET(log_diagnostics)) RGPU_INFO("Shader store {}: {} shaders", path, store.Count());
    {
      // Batch 7 (audit I): unconditional, through PortLog so it reaches the digest.
      // 0 = cold/invalidated store (translator tag changed): this run retranslates.
      char line[320];
      std::snprintf(line, sizeof(line),
                    "shader store opened: %zu shaders%s",
                    store.Count(),
                    store.Count() == 0
                        ? " (empty: cold or invalidated by a translator-tag change; "
                          "this run retranslates, expect a slow black first run)"
                        : "");
      TW2_PortLog(line);
    }
  });
  return loaded;
}
#endif

namespace renut::gpu {

uint64_t HashShaderContainer(const uint8_t *container) {
  const auto *header = reinterpret_cast<const d3d::ShaderContainer *>(container);
  const size_t size = size_t(u32(header->virtualSize)) + u32(header->physicalSize);
  return XXH3_64bits(container, size);
}

const ShaderCacheEntry *FindShaderEntry(uint64_t hash) {
#if defined(RENUT_SHADER_STORE)
  if (!LoadShaderCacheFile())
    return nullptr;
  const renut::nxs::StoredShader *stored = renut::nxs::ShaderStore::Get().Find(hash);
  return stored ? &stored->entry : nullptr;
#endif
#if defined(RENUT_SHADER_CACHE_FILE)
  if (!LoadShaderCacheFile())
    return nullptr;
#endif
  if (g_shaderCacheLayout != kShaderCacheLayout) {
    static bool logged = false;
    if (!logged) {
      RGPU_ERROR("Shader cache layout {} does not match the renderer's {}; rebuild it",
                 g_shaderCacheLayout, kShaderCacheLayout);
      logged = true;
    }
    return nullptr;
  }
  const ShaderCacheEntry *begin = g_shaderCacheEntries;
  const ShaderCacheEntry *end = begin + g_shaderCacheEntryCount;
  const ShaderCacheEntry *it = std::lower_bound(
      begin, end, hash, [](const ShaderCacheEntry &e, uint64_t h) { return e.hash < h; });
  return (it != end && it->hash == hash) ? it : nullptr;
}

void ShaderBoolSpecMask(const ShaderCacheEntry &entry, uint32_t mask[8]) {
  std::fill(mask, mask + 8, 0u);
#if defined(PLUME_DEKO3D)
  // tw2de: the GLSL package lists them (the SPIR-V cache need not be unpacked for deko3d).
  if (IsDeko3D()) {
    tw2de::renut_gpu::deko3d::BoolSpecMask(entry.hash, mask);
    return;
  }
#endif
  if (!IsVulkan() || entry.spirvSize == 0)
    return;
  const uint8_t *cache = Decompress(g_spirv, g_compressedSpirvCache, g_spirvCacheCompressedSize,
                                    g_spirvCacheDecompressedSize, "SPIR-V");
  if (!cache)
    return;
  const uint8_t *smol = cache + entry.spirvOffset;
  std::vector<uint8_t> spirv(smolv::GetDecodedBufferSize(smol, entry.spirvSize));
  if (spirv.size() < 20 || !smolv::Decode(smol, entry.spirvSize, spirv.data(), spirv.size()))
    return;
  // After the five header words, each instruction's first word is (word count << 16) | opcode. OpDecorate (71):
  // target, decoration, literals; SpecId is decoration 1.
  const auto *words = reinterpret_cast<const uint32_t *>(spirv.data());
  const size_t count = spirv.size() / 4;
  for (size_t i = 5; i < count;) {
    const uint32_t length = words[i] >> 16, opcode = words[i] & 0xFFFF;
    if (length == 0)
      break;
    if (opcode == 71 && length >= 4 && i + 3 < count && words[i + 2] == 1) {
      const uint32_t id = words[i + 3];
      if (id >= 1000 && id < 1256)
        mask[(id - 1000) / 32] |= 1u << ((id - 1000) % 32);
    }
    i += length;
  }
}

// tw2de (2026-12-08): the descriptor sets a guest shader's SPIR-V declares, logged when it reaches a new high. The draw
// layout holds four sets (the heaps' one set, the three constant buffers: pipeline.cpp's BuildDrawLayout), and a shader
// that declares a higher set cannot be made into a pipeline on this device (maxBoundDescriptorSets is 4). The guest
// GLSL header's set-15 address window and memexport buffers would show up here first.
void NoteShaderSets(const void *data, size_t bytes, uint64_t hash) {
  const auto *words = static_cast<const uint32_t *>(data);
  const size_t count = bytes / 4;
  uint32_t max_set = 0;
  for (size_t i = 5; i < count;) {
    const uint32_t length = words[i] >> 16, opcode = words[i] & 0xFFFF;
    if (length == 0)
      break;
    // OpDecorate (71): target id, decoration, operands. DescriptorSet is decoration 34.
    if (opcode == 71 && length >= 4 && words[i + 2] == 34)
      max_set = std::max(max_set, words[i + 3]);
    i += length;
  }
  static std::atomic<uint32_t> highest{0};
  uint32_t seen = highest.load(std::memory_order_relaxed);
  while (max_set > seen && !highest.compare_exchange_weak(seen, max_set, std::memory_order_relaxed)) {
  }
  if (max_set > seen)
    fprintf(stderr, "TW2Shader: shader %016llX declares descriptor set %u (highest so far); the draw layout has 4\n",
            static_cast<unsigned long long>(hash), max_set);
}

std::unique_ptr<plume::RenderShader> CreateCachedShader(plume::RenderDevice *device,
                                                        const ShaderCacheEntry &entry) {
  if (!device)
    return nullptr;

#if defined(PLUME_DEKO3D)
  // tw2de (2026-10-17): the deko3d back end's GLSL for uam, from the package in the NRO.
  if (IsDeko3D())
    return tw2de::renut_gpu::deko3d::CreateGameShader(device, entry.hash);
#endif

#if defined(RENUT_SHADER_STORE)
  // tw2de (2026-12-06): with the shader store, the payload the translation wrote for the Vulkan back end is the
  // shader's own smol-v SPIR-V container (not the GLSL text uam takes), so it comes from the store, not the packed
  // cache, which a store build does not have.
  if (IsVulkan() && LoadShaderCacheFile()) {
    auto &store = renut::nxs::ShaderStore::Get();
    const renut::nxs::StoredShader *stored = store.Find(entry.hash);
    std::vector<uint8_t> container;
    if (stored && store.ReadSpirv(*stored, container) && !container.empty()) {
      // tw2de (2026-12-17): the store's payload is a zstd frame around the smol-v blob, not the blob. The writer packs
      // it that way (nx_shaders/xenos_spirv.cpp: TranslateToSpirv -> PackSpirv, zstd level 19 over smolv::Encode), and
      // this reader used to hand the frame straight to smolv, whose first check is the "SMOL" magic
      // (renut_thirdparty/src/smolv.cpp, smolv_CheckSmolHeader). Every stored shader therefore failed at that check:
      // the 04:5x log's 153 "SPIR-V decode failed for stored shader" lines are all this. UnpackSpirv does the zstd
      // step and the smol-v decode; the plain smol-v path stays as a fallback for a store written before packing.
      std::vector<uint8_t> spirv;
      if (!renut::nxs::UnpackSpirv(container, spirv)) {
        spirv.resize(smolv::GetDecodedBufferSize(container.data(), container.size()));
        if (spirv.size() < 20 || !smolv::Decode(container.data(), container.size(), spirv.data(), spirv.size())) {
          // tw2de (2026-12-17): a payload written by the run-time capture path is not a container at all.
          // CaptureMissingShader translates with nx_shaders/xenos_glsl.cpp's Translate, which sets
          // entry.spirvSize = the GLSL's length, so what the store holds for that entry is the translator's GLSL. The
          // pre-pass stores the same GLSL only after compiling it (TranslateToSpirv), and that compiler is on the
          // device, so compile it here rather than fail: this is the payload kind the 04:5x run's 137 shaders are.
          spirv.clear();
          std::string log;
          if (!renut::nxs::CompileGlslToSpirv(std::string(container.begin(), container.end()), stored->pixel, spirv,
                                              log)) {
            NoteShaderCompileMilestone(
                "failed", g_shaders_failed.fetch_add(1, std::memory_order_relaxed) + 1);
            static std::atomic<unsigned> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
              RGPU_ERROR("stored shader {:016X} is neither a SPIR-V container nor GLSL that compiles: {}", entry.hash,
                         log.substr(0, 300));
            }
            return nullptr;
          }
          NoteShaderCompileMilestone(
              "glsl-compiled", g_shaders_glsl_compiled.fetch_add(1, std::memory_order_relaxed) + 1);
          static std::atomic<unsigned> compiled{0};
          if (compiled.fetch_add(1, std::memory_order_relaxed) < 4) {
            RGPU_INFO("stored shader {:016X}: the payload is the translator's GLSL, compiled to {} bytes of SPIR-V",
                      entry.hash, spirv.size());
          }
        }
      }
      NoteShaderSets(spirv.data(), spirv.size(), entry.hash);
      return device->createShader(spirv.data(), spirv.size(), "main", plume::RenderShaderFormat::SPIRV);
    }
  }
#endif

  if (IsVulkan()) {
    const uint8_t *cache = Decompress(g_spirv, g_compressedSpirvCache, g_spirvCacheCompressedSize,
                                      g_spirvCacheDecompressedSize, "SPIR-V");
    if (!cache || entry.spirvSize == 0)
      return nullptr;
    const uint8_t *smol = cache + entry.spirvOffset;
    std::vector<uint8_t> spirv(smolv::GetDecodedBufferSize(smol, entry.spirvSize));
    if (spirv.empty() || !smolv::Decode(smol, entry.spirvSize, spirv.data(), spirv.size())) {
      RGPU_ERROR("SPIR-V decode failed for shader {:016X}", entry.hash);
      return nullptr;
    }
    NoteShaderSets(spirv.data(), spirv.size(), entry.hash);
    return device->createShader(spirv.data(), spirv.size(), "main",
                                plume::RenderShaderFormat::SPIRV);
  }

#if defined(_WIN32)
  const uint8_t *cache = Decompress(g_dxil, g_compressedDxilCache, g_dxilCacheCompressedSize,
                                    g_dxilCacheDecompressedSize, "DXIL");
  if (!cache || entry.dxilSize == 0)
    return nullptr;
  return device->createShader(cache + entry.dxilOffset, entry.dxilSize, "main",
                              plume::RenderShaderFormat::DXIL);
#else
  return nullptr;
#endif
}

uint64_t ShaderCacheHostBytes() {
  return g_decompressed_bytes.load(std::memory_order_relaxed);
}

void FlushShaderCaptureSync() {
#if defined(RENUT_SHADER_STORE)
  std::lock_guard lock(g_capture_sync_mutex);
  if (g_capture_pending)
    SyncCaptureLocked("first scan-out present");
#endif
}

const ShaderCacheEntry *CaptureMissingShader(const uint8_t *container, bool pixel_shader, uint64_t hash) {
#if defined(RENUT_SHADER_STORE)
  // tw2de (2026-10-21): translated here and now (default.xex's shaders, which no game file has), into the store
  // for the next starts; uam compiles it when a draw first needs it.
  if (LoadShaderCacheFile()) {
    auto &store = renut::nxs::ShaderStore::Get();
    if (const renut::nxs::StoredShader *have = store.Find(hash))
      return &have->entry;
    const auto *header = reinterpret_cast<const d3d::ShaderContainer *>(container);
    const size_t size = size_t(u32(header->virtualSize)) + u32(header->physicalSize);
    {
      std::lock_guard lock(g_capture_mutex);
      if (g_captured.count(hash))
        return nullptr;  // it did not translate before
    }
    // tw2de (2026-10-23): kept for the next translation too (nx_shaders/container_cache.h).
    {
      auto &cache = renut::nxs::ContainerCache::Get();
      if (cache.Open(tw2de::renut_gpu::ShaderDataPath("tw2de_shader_containers").string())) {
        cache.Add(hash, container, size);
        MarkCapturePending();  // batch 8 M2: synced in batches, not per shader
      }
    }
    renut::nxs::TranslatedShader t;
    // tw2de (2026-12-17): the capture stores the translator's GLSL, as it always did, and the reader compiles it.
    //
    // The 15:0x run's writer packed SPIR-V here (TranslateToSpirv, which compiles on the device before storing). Every
    // vertex shader the game asked for then failed that compile and was not stored at all: 84 "did not translate"
    // lines, all vertex, and the store went from 137 entries to 95. Storing the GLSL keeps the entry - the reader
    // compiles it when it is used and logs glslang's own message when that fails, which is the one thing the capture
    // path could never say. Reverting is this block: the packing writer is 81692ba.
    if (renut::nxs::Translate(container, size, t)) {
      if (const renut::nxs::StoredShader *added = store.Add(t)) {
        NoteCapturedShader();  // batch 8 M2: batched fsync (32 shaders / 2 s)
        NoteShaderCompileMilestone(
            "translated", g_shaders_translated.fetch_add(1, std::memory_order_relaxed) + 1);
        RGPU_INFO("Shader {:016X} ({}) translated at run time into the shader store", hash, pixel_shader ? "pixel" : "vertex");
        return &added->entry;
      }
    }
    NoteShaderCompileMilestone("failed",
                               g_shaders_failed.fetch_add(1, std::memory_order_relaxed) + 1);
    std::lock_guard lock(g_capture_mutex);
    g_captured.insert(hash);
    RGPU_ERROR("Shader {:016X} ({}) did not translate", hash, pixel_shader ? "pixel" : "vertex");
    return nullptr;
  }
#endif
  std::lock_guard lock(g_capture_mutex);
  if (!g_captured.insert(hash).second)
    return nullptr;

  const auto *header = reinterpret_cast<const d3d::ShaderContainer *>(container);
  const size_t size = size_t(u32(header->virtualSize)) + u32(header->physicalSize);
  // tw2de: next to the executable (on the Switch, the NRO's folder), not the working directory.
  const std::filesystem::path dir = tw2de::renut_gpu::NextToExecutable(REXCVAR_GET(renut_shader_capture_dir));
  const std::filesystem::path path =
      dir / fmt::format("{}_{:016x}.bin", pixel_shader ? "ps" : "vs", hash);

  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  std::ofstream out(path, std::ios::binary);
  if (out)
    out.write(reinterpret_cast<const char *>(container), std::streamsize(size));
  if (!out) {
    RGPU_WARN("Shader {:016X} is not in the shader cache and could not be captured to {}", hash,
              path.string());
    return nullptr;
  }
  RGPU_WARN("Shader {:016X} is not in the shader cache: captured to {}, the next build adds it",
            hash, path.string());
  return nullptr;
}

// Batch 7 (audit I): HUD readout (src/android_bridge.cpp, weak there).
extern "C" void TW2_ShaderCompileCounts(unsigned long long *translated,
                                        unsigned long long *glsl_compiled,
                                        unsigned long long *failed) {
  if (translated)
    *translated = g_shaders_translated.load(std::memory_order_relaxed);
  if (glsl_compiled)
    *glsl_compiled = g_shaders_glsl_compiled.load(std::memory_order_relaxed);
  if (failed)
    *failed = g_shaders_failed.load(std::memory_order_relaxed);
}

} // namespace renut::gpu
