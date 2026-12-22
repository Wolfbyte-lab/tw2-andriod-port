// tw2de (2026-12-22): can the harness draw at all?
//
// The harness runs the guest with no graphics system - "Runtime initialized without graphics system (native rendering
// mode)" - so it can never answer a question about what a draw writes. This is the first step of changing that: create
// the same renderer the port uses on the phone (plume's Vulkan backend), render one clear into a texture with no window
// and no swapchain, read the pixels back, and print what came out. If this prints the colour that was cleared, the
// harness can render, and everything after it is the port's own drawing rather than a question.
//
// It runs as `tw2_harness <xex> <seconds> selftest`, before the guest, and exits. On the CI runner the Vulkan device is
// mesa's software rasteriser (lavapipe), which is a real device as far as the port is concerned.
#include <cstdint>
#include <cstdio>

#include <plume_render_interface.h>

// tw2de: plume's Vulkan entry point is declared where the port calls it (gpu/backend/backend.cpp), not in a header.
// The no-argument overload makes a device with no window, which is exactly what a runner without a display needs.
namespace plume {
std::unique_ptr<RenderInterface> CreateVulkanInterface();
}

namespace {

// The port's own clear colour for this test: nothing subtle, so a wrong channel order shows.
constexpr float kClear[4] = {0.25f, 0.50f, 0.75f, 1.00f};

}  // namespace

// 0 when a texture was cleared and read back with the colour asked for, 1 when the renderer could not be created,
// 2 when the pixels came back wrong.
int Tw2HarnessRenderSelftest() {
  std::printf("SELFTEST: start\n");
  std::fflush(stdout);
  const uint32_t width = 320, height = 180;
  auto interface = plume::CreateVulkanInterface();
  if (!interface) {
    std::printf("SELFTEST: no Vulkan render interface (no device on this box?)\n");
    return 1;
  }
  auto device = interface->createDevice();
  if (!device) {
    std::printf("SELFTEST: the render interface made no device\n");
    return 1;
  }
  std::printf("SELFTEST: device created\n");

  plume::RenderTextureDesc target_desc =
      plume::RenderTextureDesc::Texture2D(width, height, 1, plume::RenderFormat::B8G8R8A8_UNORM);
  target_desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  auto target = device->createTexture(target_desc);
  if (!target) {
    std::printf("SELFTEST: the target texture was not created\n");
    return 1;
  }
  const plume::RenderTexture *attachment = target.get();
  auto framebuffer = device->createFramebuffer(plume::RenderFramebufferDesc(&attachment, 1));
  const uint32_t row_texels = (width + 63) & ~63u;  // rows in 256-byte multiples, as the port's capture does
  auto readback = device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(row_texels) * height * 4));
  auto queue = device->createCommandQueue(plume::RenderCommandListType::DIRECT);
  auto fence = device->createCommandFence();
  if (!framebuffer || !readback || !queue || !fence) {
    std::printf("SELFTEST: framebuffer, read-back buffer, queue or fence was not created\n");
    return 1;
  }
  auto cmd = queue->createCommandList();
  if (!cmd) {
    std::printf("SELFTEST: no command list\n");
    return 1;
  }

  cmd->begin();
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(target.get(), plume::RenderTextureLayout::COLOR_WRITE));
  cmd->setFramebuffer(framebuffer.get());
  cmd->clearColor(0, plume::RenderColor(kClear[0], kClear[1], kClear[2], kClear[3]));
  cmd->setFramebuffer(nullptr);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderTextureBarrier(target.get(), plume::RenderTextureLayout::COPY_SOURCE));
  const plume::RenderBox box(0, 0, int32_t(width), int32_t(height));
  cmd->copyTextureRegion(plume::RenderTextureCopyLocation::PlacedFootprint(
                             readback.get(), plume::RenderFormat::B8G8R8A8_UNORM, width, height, 1, row_texels),
                         plume::RenderTextureCopyLocation::Subresource(target.get()), 0, 0, 0, &box);
  cmd->end();
  queue->executeCommandLists(cmd.get(), fence.get());
  queue->waitForCommandFence(fence.get());
  std::printf("SELFTEST: cleared %ux%u to %.2f %.2f %.2f and read it back\n", width, height, kClear[0], kClear[1],
              kClear[2]);

  const auto *pixels = static_cast<const uint8_t *>(readback->map());
  if (!pixels) {
    std::printf("SELFTEST: the read-back buffer did not map\n");
    return 1;
  }
  // BGRA in the buffer; sampled every 32 pixels so the answer is one line.
  uint64_t sum_b = 0, sum_g = 0, sum_r = 0, sum_a = 0, counted = 0;
  for (uint32_t y = 0; y < height; y += 8) {
    const uint8_t *row = pixels + size_t(y) * row_texels * 4;
    for (uint32_t x = 0; x < width; x += 8) {
      const uint8_t *px = row + size_t(x) * 4;
      sum_b += px[0];
      sum_g += px[1];
      sum_r += px[2];
      sum_a += px[3];
      ++counted;
    }
  }
  readback->unmap();
  const uint64_t n = counted ? counted : 1;
  const uint64_t mean_r = sum_r / n, mean_g = sum_g / n, mean_b = sum_b / n, mean_a = sum_a / n;
  std::printf("SELFTEST: read back mean R %llu G %llu B %llu A %llu over %llu pixels (expected R 63 G 127 B 191 A 255)\n",
              static_cast<unsigned long long>(mean_r), static_cast<unsigned long long>(mean_g),
              static_cast<unsigned long long>(mean_b), static_cast<unsigned long long>(mean_a),
              static_cast<unsigned long long>(counted));
  const bool ok = mean_r >= 60 && mean_r <= 66 && mean_g >= 124 && mean_g <= 130 && mean_b >= 188 && mean_b <= 194;
  std::printf("SELFTEST: %s\n", ok ? "the harness draws: the clear reached the texture and came back"
                                   : "the clear did not come back as it went in");
  return ok ? 0 : 2;
}
