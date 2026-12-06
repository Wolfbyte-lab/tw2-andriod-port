#include "renut_engine/gpu/nx_shaders/prepass_android.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "renut_engine/gpu/nx_shaders/glsl_spirv.h"
#include "renut_engine/gpu/nx_shaders/shader_scan.h"
#include "renut_engine/gpu/nx_shaders/shader_store.h"
#include "renut_engine/gpu/nx_shaders/xenos_spirv.h"

namespace renut::nxs {

namespace {

std::thread g_thread;
std::atomic<bool> g_running{false};
std::mutex g_status_mutex;
std::string g_status;

void SetStatus(const std::string &line) {
  std::lock_guard<std::mutex> lock(g_status_mutex);
  g_status = line;
}

// The SPIR-V compiler the pre-pass and the dump use: glslang's GLSL front end, on the device.
bool CompileForStore(const std::string &glsl, bool pixel, std::vector<uint8_t> &spirv, std::string &log) {
  return CompileGlslToSpirv(glsl, pixel, spirv, log);
}

}  // namespace

uint32_t DumpFirstShaders(const std::string &root, const std::string &path, uint32_t count, std::string &log) {
  log.clear();
  if (root.empty() || path.empty() || count == 0) {
    log = "no game folder or no dump path";
    return 0;
  }
  FILE *out = std::fopen(path.c_str(), "wb");
  if (!out) {
    log = "cannot write the dump";
    return 0;
  }
  std::fprintf(out, "# tw2de shader dump: the first %u shaders found under the game folder, each one's GLSL and what\n"
                    "# the SPIR-V compiler said. Send this file as it is.\n", count);
  const std::vector<std::pair<std::string, uint64_t>> files = ListGameFiles(root);
  std::fprintf(out, "# %zu game files\n", files.size());
  uint32_t written = 0;
  ScanStats stats;
  for (const auto &file : files) {
    if (written >= count)
      break;
    ScanFileRange(file.first, 0, file.second,
                  [&](const uint8_t *container, size_t size) {
                    if (written >= count)
                      return;
                    TranslatedShader translated;
                    std::vector<uint8_t> spirv;
                    std::string compile_log;
                    const bool translated_ok =
                        TranslateToSpirv(container, size, translated, CompileForStore);
                    std::fprintf(out, "\n== shader %u: container %zu bytes, %s, hash %016llX\n", written, size,
                                 translated.pixel ? "pixel" : "vertex",
                                 static_cast<unsigned long long>(translated.hash));
                    std::fprintf(out, "-- container (hex, big-endian as the game has it):\n");
                    for (size_t i = 0; i < size && i < 4096; i++)
                      std::fprintf(out, "%02X", container[i]);
                    std::fprintf(out, "%s\n", size > 4096 ? " ... (first 4096 bytes)" : "");
                    if (translated_ok) {
                      std::fprintf(out, "-- compiled: %u bytes of SPIR-V, %u bytes in the store's container\n",
                                   unsigned(translated.entry.spirvSize), unsigned(translated.entry.spirvSize));
                    } else {
                      std::fprintf(out, "-- COMPILE FAILED: %s\n", compile_log.substr(0, 2000).c_str());
                    }
                    written++;
                  },
                  stats);
  }
  std::fclose(out);
  if (written == 0)
    log = "no shader containers found in the game folder";
  return written;
}

bool StartAndroidPrepass(const AndroidPrepassOptions &options, PrepassProgress *progress, plume::RenderDevice *device,
                         VulkanShaderRegistry *registry) {
  if (g_running.load())
    return false;
  if (!device || !registry || !progress) {
    SetStatus("no renderer yet");
    return false;
  }
  auto &store = ShaderStore::Get();
  if (!store.Open(options.store_path)) {
    SetStatus("the shader store could not be opened");
    return false;
  }
  g_running.store(true);
  SetStatus("looking for the game's shaders");
  g_thread = std::thread([options, progress, device, registry] {
    // The dump first: it has to exist even when the compiles fail, because it is what says why.
    if (!options.dump_path.empty()) {
      std::string log;
      const uint32_t dumped = DumpFirstShaders(options.game_root, options.dump_path, options.dump_shaders, log);
      SetStatus(dumped ? "checked the first " + std::to_string(dumped) + " shaders"
                       : "could not check the shaders: " + log);
    }
    PrepassConfig config;
    config.game_root = options.game_root;
    config.store_path = options.store_path;
    config.threads = options.threads;
    config.log = [](const std::string &line) { SetStatus(line); };
    // The Vulkan back end's compile: each stored shader's SPIR-V container becomes a plume shader (no uam, no DKSH).
    ConfigureVulkanCompile(config, device, registry);
    RunPrepass(config, *progress);
    SetStatus(progress->compile_failed.load() == 0
                  ? "the game's shaders are ready"
                  : std::to_string(progress->compile_failed.load()) + " shaders could not be compiled");
    g_running.store(false);
  });
  return true;
}

bool AndroidPrepassRunning() { return g_running.load(); }

void WaitAndroidPrepass() {
  if (g_thread.joinable())
    g_thread.join();
}

std::string AndroidPrepassStatus() {
  std::lock_guard<std::mutex> lock(g_status_mutex);
  return g_status;
}

}  // namespace renut::nxs
