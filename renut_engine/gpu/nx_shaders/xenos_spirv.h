// tw2de (2026-12-06): the write side of the SPIR-V store payload. The store keeps one payload per shader; the deko3d
// back end's is GLSL text for uam (xenos_glsl.h, Translate), the Vulkan back end's is the same shader as a smol-v +
// zstd SPIR-V container, which ShaderStore::ReadSpirv hands back and CreateCachedShader turns into a plume shader.
//
// The translation is the one the deko3d back end uses (Translate, GLSL), with its header retargeted from
// GL_ARB_bindless_texture handles to the renderer's descriptor arrays, so a plain GLSL -> SPIR-V compiler takes it:
// on the device, glslang's GLSL front end (glsl_spirv.h). No dxc: the HLSL the recompiler can also emit needs
// byte-address buffers, which glslang's HLSL front end cannot parse and dxc (the only alternative) is not buildable
// for this project.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "renut_engine/gpu/nx_shaders/spirv_container.h"
#include "renut_engine/gpu/nx_shaders/xenos_glsl.h"

namespace renut::nxs {

// Compiles one shader's HLSL to SPIR-V. dxc on the device, or anything that produces the same SPIR-V; 'pixel' is the
// stage (it decides the dxc profile and -fvk-invert-y, which only the vertex stage takes).
using SpirvCompileFn = std::function<bool(const std::string &hlsl, bool pixel, std::vector<uint8_t> &spirv,
                                          std::string &log)>;

// Translate(), but for the Vulkan back end: the guest container -> HLSL -> SPIR-V -> the packed container, which goes
// in out.glsl (the store's payload field) with entry.spirvSize = its size. The metadata (masks, vertex inputs,
// literals, flags) is Translate's, read from the same recompiler run. False: not a container, or the compile failed
// (out untouched), which the pre-pass records as a translation failure.
bool TranslateToSpirv(const uint8_t *container, size_t size, TranslatedShader &out,
                      const SpirvCompileFn &compile);

}  // namespace renut::nxs
