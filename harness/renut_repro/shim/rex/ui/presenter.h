// Tier 2/3 host repro shim: only rex::ui::RawImage is used by renut.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rex::ui {

struct RawImage {
  uint32_t width = 0;
  uint32_t height = 0;
  size_t stride = 0;
  std::vector<uint8_t> data;
};

}  // namespace rex::ui
