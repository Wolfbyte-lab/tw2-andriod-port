#pragma once
#include <cstdint>
#include <rex/image_info.h>
struct PPCContext;
// Same SDK/build ABI required. Created on device from the owner's exact input.
struct Tw2LocalPluginV1 {
  uint32_t abi_version;
  uint32_t descriptor_bytes;
  const char* input_sha256;
  const rex::PPCImageInfo* image;
  void (*entry)(PPCContext&, uint8_t*);
};
using Tw2GetLocalPluginV1 = const Tw2LocalPluginV1* (*)();
