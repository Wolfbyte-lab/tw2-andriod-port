// tw2de (2026-12-06): the shader pre-pass on Android. The Switch's driver (shader_prepass_switch.cpp) is newlib, uam
// and core pinning; this one is the same pre-pass on a plain thread: scan the imported game folder, translate each
// shader, compile it to SPIR-V with glslang (glsl_spirv.h) and keep it in the store (shader_store.h). Before that it
// writes the dump: the first few shaders it finds, their emitted GLSL and what the compiler said, in one small file
// the player can send back when something fails to compile.
#pragma once

#include <cstdint>
#include <string>

#include <plume_render_interface.h>

#include "renut_engine/gpu/nx_shaders/shader_compile_vulkan.h"
#include "renut_engine/gpu/nx_shaders/shader_prepass.h"

namespace renut::nxs {

struct AndroidPrepassOptions {
  std::string game_root;   // the imported game folder (searched recursively for the .bin files)
  std::string store_path;  // the store's base name: the .idx and .dat are made from it, in the same folder
  int threads = 3;
  // The dump, written before any of the store's work so it exists even when the compile fails: the first
  // dump_shaders containers, each one's GLSL and the compiler's answer, as text. Empty: no dump.
  std::string dump_path;
  uint32_t dump_shaders = 20;
};

// Starts the pre-pass on a thread of its own and returns at once (false: it is already running, or the store could not
// be opened). *progress is the caller's to read while it runs; the shaders it makes are kept in registry, keyed by the
// shader's hash.
bool StartAndroidPrepass(const AndroidPrepassOptions &options, PrepassProgress *progress, plume::RenderDevice *device,
                         VulkanShaderRegistry *registry);

bool AndroidPrepassRunning();
void WaitAndroidPrepass();  // for a caller that wants the first frame after it (and the tests)

// One line for the screen: what the pre-pass is doing, in the player's terms. Empty when it has not run.
std::string AndroidPrepassStatus();

// The dump on its own: the first 'count' containers the scan finds under root, each translated and compiled, written to
// path as text (bounded: 40 KB of GLSL a shader, 4 MB a file). Returns how many it wrote; log says why when it is none.
uint32_t DumpFirstShaders(const std::string &root, const std::string &path, uint32_t count, std::string &log);

}  // namespace renut::nxs
