#include "renut_engine/gpu/nx_shaders/spirv_container.h"

#include <zstd.h>

#include <smolv.h>

namespace renut::nxs {

bool PackSpirv(const std::vector<uint8_t> &spirv, std::vector<uint8_t> &container) {
  container.clear();
  if (spirv.size() < 20 || spirv.size() % 4 != 0)
    return false;
  smolv::ByteArray smol;
  if (!smolv::Encode(spirv.data(), spirv.size(), smol))
    return false;
  // A frame of its own: the container carries no size of its own, the store has the decompressed size (spirvSize).
  container.resize(ZSTD_compressBound(smol.size()));
  const size_t n = ZSTD_compress(container.data(), container.size(), smol.data(), smol.size(), 19);
  if (ZSTD_isError(n))
    return false;
  container.resize(n);
  return true;
}

bool UnpackSpirv(const std::vector<uint8_t> &container, std::vector<uint8_t> &spirv) {
  spirv.clear();
  if (container.empty())
    return false;
  // ZSTD_compress writes the frame's content size, so the smol-v blob's size is known without decoding it.
  const unsigned long long smol_size = ZSTD_getFrameContentSize(container.data(), container.size());
  if (smol_size == ZSTD_CONTENTSIZE_ERROR || smol_size == ZSTD_CONTENTSIZE_UNKNOWN || smol_size == 0 ||
      smol_size > (64u << 20))
    return false;
  std::vector<uint8_t> smol(static_cast<size_t>(smol_size));
  const size_t n = ZSTD_decompress(smol.data(), smol.size(), container.data(), container.size());
  if (ZSTD_isError(n) || n != smol.size())
    return false;
  const size_t decoded = smolv::GetDecodedBufferSize(smol.data(), smol.size());
  if (decoded < 20 || decoded % 4 != 0)
    return false;
  spirv.resize(decoded);
  return smolv::Decode(smol.data(), smol.size(), spirv.data(), spirv.size());
}

}  // namespace renut::nxs
