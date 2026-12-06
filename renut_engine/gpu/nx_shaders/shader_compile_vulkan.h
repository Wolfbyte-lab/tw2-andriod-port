// tw2de (2026-12-06): the pre-pass's compile phase without uam, for the Vulkan back end. Phase 1 (scan, translate)
// is unchanged and fills the store; phase 2's compile is plume shader creation from each stored shader's SPIR-V
// container, through the same CreateCachedShader path a draw takes, so a shader the pre-pass cannot make is one the
// first draw could not make either. The failures land in the store as before (ShaderStore::AddFailure, the prepass's
// compile_failed), and nothing is written to the DKSH cache, which only deko3d reads.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <plume_render_interface.h>

#include "renut_engine/gpu/nx_shaders/shader_prepass.h"

namespace renut::nxs {

// The shaders the compile phase made, keyed by the shader's hash (what the DKSH cache's keys are on the Switch), so
// they stay alive for the renderer to draw with. One per device.
class VulkanShaderRegistry {
 public:
  plume::RenderShader *Find(uint64_t key) const;
  void Add(uint64_t key, std::unique_ptr<plume::RenderShader> shader);
  size_t Count() const;

 private:
  mutable std::mutex mutex_;
  std::unordered_map<uint64_t, std::unique_ptr<plume::RenderShader>> shaders_;
};

// Installs the Vulkan compile hooks on config: compile, have_dksh (is it made already) and store_dksh (a no-op: the
// registry keeps them). Nothing else of the pre-pass changes: its phases, progress, failure bookkeeping and the
// store's own writes are the same as the Switch's.
void ConfigureVulkanCompile(PrepassConfig &config, plume::RenderDevice *device, VulkanShaderRegistry *registry);

}  // namespace renut::nxs
