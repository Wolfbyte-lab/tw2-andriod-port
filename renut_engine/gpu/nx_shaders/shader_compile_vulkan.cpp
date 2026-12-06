#include "renut_engine/gpu/nx_shaders/shader_compile_vulkan.h"

#include "renut_engine/gpu/nx_shaders/shader_store.h"
#include "renut_engine/gpu/render/shader_library.h"

namespace renut::nxs {

plume::RenderShader *VulkanShaderRegistry::Find(uint64_t key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = shaders_.find(key);
  return it == shaders_.end() ? nullptr : it->second.get();
}

void VulkanShaderRegistry::Add(uint64_t key, std::unique_ptr<plume::RenderShader> shader) {
  std::lock_guard<std::mutex> lock(mutex_);
  shaders_[key] = std::move(shader);
}

size_t VulkanShaderRegistry::Count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return shaders_.size();
}

void ConfigureVulkanCompile(PrepassConfig &config, plume::RenderDevice *device, VulkanShaderRegistry *registry) {
  if (!device || !registry)
    return;
  // Made already: the registry has it (a second start's pre-pass makes nothing).
  config.have_dksh = [registry](uint64_t key) { return registry->Find(key) != nullptr; };
  config.compile = [device, registry](bool /*pixel*/, const StoredShader &s, const std::string & /*glsl*/,
                                      std::vector<uint8_t> &out, std::string &log) {
    out.clear();
    if (registry->Find(s.entry.hash))
      return true;
    std::unique_ptr<plume::RenderShader> shader = gpu::CreateCachedShader(device, s.entry);
    if (!shader) {
      log = "plume shader creation failed: no SPIR-V container in the store for this shader";
      return false;
    }
    registry->Add(s.entry.hash, std::move(shader));
    return true;
  };
  // Nothing to write: the DKSH cache is deko3d's, and the registry keeps what was made.
  config.store_dksh = [](uint64_t /*key*/, const std::vector<uint8_t> & /*dksh*/) {};
}

}  // namespace renut::nxs
