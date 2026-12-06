#include "renut_engine/gpu/nx_shaders/xenos_spirv.h"

#include "renut_engine/gpu/nx_shaders/spirv_container.h"

#include <cstring>

namespace renut::nxs {

bool TranslateToSpirv(const uint8_t *container, size_t size, TranslatedShader &out, const SpirvCompileFn &compile) {
  if (!compile)
    return false;
  // The same translation the deko3d back end uses, with the GLSL header retargeted to the renderer's descriptor arrays
  // (shader_common_glsl.h): then that GLSL becomes SPIR-V here, and the SPIR-V the store's payload.
  TranslatedShader translated;
  if (!Translate(container, size, translated))
    return false;
  std::vector<uint8_t> spirv;
  std::string log;
  if (!compile(translated.glsl, translated.pixel, spirv, log))
    return false;
  std::vector<uint8_t> payload;
  if (!PackSpirv(spirv, payload))
    return false;
  translated.glsl.assign(reinterpret_cast<const char *>(payload.data()), payload.size());
  translated.entry.spirvSize = uint32_t(payload.size());
  out = std::move(translated);
  return true;
}

}  // namespace renut::nxs
