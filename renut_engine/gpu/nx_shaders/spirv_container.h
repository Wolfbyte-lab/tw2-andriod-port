// tw2de (2026-12-06): the SPIR-V container a stored shader's payload is for the Vulkan back end: the SPIR-V, smol-v
// encoded, then zstd compressed. One frame, no dictionary (the store's GLSL dictionary is trained on GLSL text and
// the SPIR-V is already dense). ShaderStore::ReadSpirv returns these bytes; CreateCachedShader decodes them.
#pragma once

#include <cstdint>
#include <vector>

namespace renut::nxs {

bool PackSpirv(const std::vector<uint8_t> &spirv, std::vector<uint8_t> &container);
bool UnpackSpirv(const std::vector<uint8_t> &container, std::vector<uint8_t> &spirv);

}  // namespace renut::nxs
