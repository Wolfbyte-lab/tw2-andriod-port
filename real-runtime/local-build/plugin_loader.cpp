#include "plugin_loader.h"
#include <cstring>
#include <dlfcn.h>
namespace {
constexpr auto kExactInput = "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0";
}
Tw2LocalPlugin::~Tw2LocalPlugin() { if (handle_) dlclose(handle_); }
bool Tw2LocalPlugin::Load(const std::filesystem::path& path, std::string& error) {
  if (handle_) { error = "Plugin already loaded; restart required"; return false; }
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) { const char* detail = dlerror(); error = detail ? detail : "Local plugin load failed"; return false; }
  auto getter = reinterpret_cast<Tw2GetLocalPluginV1>(dlsym(handle,"tw2_get_local_plugin_v1"));
  const auto* descriptor = getter ? getter() : nullptr;
  if (!descriptor || descriptor->abi_version != 1 || descriptor->descriptor_bytes != sizeof(Tw2LocalPluginV1) ||
      !descriptor->input_sha256 || std::strcmp(descriptor->input_sha256,kExactInput) ||
      !descriptor->image || !descriptor->image->func_mappings || !descriptor->entry ||
      descriptor->image->image_base != 0x82000000 || descriptor->image->image_size != 0x1950000 ||
      descriptor->image->code_base != 0x82340000 || descriptor->image->code_size != 0x1084CEC) {
    error = "Local plugin descriptor or exact-input layout mismatch"; dlclose(handle); return false;
  }
  handle_ = handle; descriptor_ = descriptor; error.clear(); return true;
}
