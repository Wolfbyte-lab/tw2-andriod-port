// tw2de (2026-12-09, Android port): load the ReXGlue Xenos GPU plugin for the real runtime.
//
// Why this is not rex::system::LoadGpuPlugin: that helper looks for the plugin next to
// /proc/self/exe, which on Android is /system/bin/app_process64, so it would search /system/bin and
// never find the library. Everything else about the load is the SDK's own contract: the C entry
// points rex_gpu_abi_version / rex_gpu_create, the ABI version constant, and the POD GpuCreateInfo.
//
// This translation unit is compiled with the pinned SDK (the one upstream/rexglue-sdk is pinned to),
// and its headers for rex/system/interfaces/graphics.h and rex/system/gpu_plugin.h are byte-identical
// to the runtime's own SDK, which is what makes handing the pointer back across the boundary safe.
#include <dlfcn.h>

#include <cstdio>
#include <cstring>
#include <string>

#include <rex/system/gpu_plugin.h>

namespace {

using AbiVersionFn = uint32_t (*)();
using CreateFn = rex::system::IGraphicsSystem* (*)(uint32_t,
                                                   const rex::system::GpuCreateInfo*);

// The directory this shared library was loaded from: on Android the app's own lib directory, which is
// exactly where the plugin is packaged.
std::string OwnLibraryDir() {
  Dl_info info{};
  if (!::dladdr(reinterpret_cast<void*>(&OwnLibraryDir), &info) || !info.dli_fname) {
    return std::string();
  }
  std::string path(info.dli_fname);
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

}  // namespace

// Returns a rex::system::IGraphicsSystem* as void*, or nullptr with the reason in the log.
extern "C" void* TW2_LoadXenosGpuPlugin(const char* log_sink) {
  auto say = [log_sink](const char* fmt, const char* a, const char* b) {
    char line[512];
    std::snprintf(line, sizeof(line), fmt, a ? a : "", b ? b : "");
    if (log_sink && log_sink[0]) {
      if (FILE* f = std::fopen(log_sink, "a")) {
        std::fprintf(f, "%s\n", line);
        std::fclose(f);
      }
    }
  };

  const std::string dir = OwnLibraryDir();
  if (dir.empty()) {
    say("gpu plugin: could not determine the native library directory%s%s", "", "");
    return nullptr;
  }
  const std::string path = dir + "/librexgpu-xenos.so";
  void* library = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    say("gpu plugin: dlopen failed for %s: %s", path.c_str(), ::dlerror());
    return nullptr;
  }
  auto abi_fn = reinterpret_cast<AbiVersionFn>(::dlsym(library, "rex_gpu_abi_version"));
  auto create_fn = reinterpret_cast<CreateFn>(::dlsym(library, "rex_gpu_create"));
  if (!abi_fn || !create_fn) {
    say("gpu plugin: %s is not a ReXGlue GPU plugin (missing rex_gpu_abi_version/rex_gpu_create)%s",
        path.c_str(), "");
    return nullptr;
  }
  const uint32_t abi = abi_fn();
  if (abi != rex::system::kGpuPluginAbiVersion) {
    char a[32];
    char b[32];
    std::snprintf(a, sizeof(a), "%u", abi);
    std::snprintf(b, sizeof(b), "%u", rex::system::kGpuPluginAbiVersion);
    say("gpu plugin: ABI mismatch, plugin %s host %s", a, b);
    return nullptr;
  }
  rex::system::GpuCreateInfo info{};
  info.struct_size = sizeof(info);
  info.backend = "vulkan";
  rex::system::IGraphicsSystem* graphics = create_fn(abi, &info);
  if (!graphics) {
    say("gpu plugin: %s loaded but the factory returned no Vulkan graphics system%s",
        path.c_str(), "");
    return nullptr;
  }
  say("gpu plugin: Xenos Vulkan graphics system created from %s%s", path.c_str(), "");
  return graphics;
}
