// tw2de (2026-12-06): GLSL -> SPIR-V on the device, through glslang (the SDK's thirdparty copy, built for arm64: the
// GLSL front end, not the HLSL one, which cannot take this shader family). This is the Vulkan back end's compiler:
// the translator's GLSL goes in, the SPIR-V that becomes a store payload comes out.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace renut::nxs {

// 'pixel' picks the stage. False: the shader did not compile or link; log has glslang's messages (the pre-pass keeps
// the first 400 characters of it, as it does for uam's).
bool CompileGlslToSpirv(const std::string &source, bool pixel, std::vector<uint8_t> &spirv, std::string &log);

}  // namespace renut::nxs
