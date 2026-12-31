/**
 * @file    gpu/render/format.cpp
 */
#if defined(__aarch64__)
#include <arm_neon.h>  // TW2 (2026-11-12): SwapEndian
#endif
#include "renut_engine/gpu/render/format.h"

extern "C" bool TW2_FlagFilePresent(const char *name);  // build 618 flag gate
extern "C" void TW2_PortLog(const char *msg);          // work766: depth24 verdict line

#include "renut_engine/gpu/backend/backend.h"      // tw2de (2026-10-19): IsDeko3D
#include "renut_engine/gpu/backend/video.h"        // work766: Video::Device capabilities
#include "renut_engine/gpu/tw2de_renut_tuning.h"  // tw2de (2026-10-19): Depth24On

#include <algorithm>  // work792: std::max
#include <atomic>
#include <cstdio>     // work792: std::snprintf
#include <cstring>

#include <rex/cvar.h>
REXCVAR_DECLARE(int32_t, tw2de_msaa_samples);  // work792: surfaces.cpp
REXCVAR_DECLARE(bool, tw2de_diag_msaa_off);    // work792: surfaces.cpp

// tw2de (2026-10-25): the Xenos's packed texture and colour formats as the GPU's own (plume R10G10B10A2_UNORM,
// R5G6B5_UNORM, R5G5B5A1_UNORM, R4G4B4A4_UNORM: same bit layout, the first component in the lowest bits), uploaded as
// the guest's words. Off: expanded on the CPU to RGBA16 / RGBA8 at upload, twice the memory and the GPU's reads (and
// 2_10_10_10 render targets as RGBA16).
REXCVAR_DEFINE_BOOL(tw2de_deko3d_native_formats, true, "tw2de",
                    "deko3d renderer (2026-10-25): the game's 10:10:10:2, 5:6:5, 1:5:5:5 and 4:4:4:4 textures (and 10:10:10:2 "
                    "render targets) in the GPU's own formats; off: expanded to 16 / 8 bits a channel")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(tw2de_deko3d_depth_f24_unorm, true, "Game/Enhancements",  // TW2: on (GPU 39.1 -> 35.5 ms a frame)
                    "deko3d renderer (TW2, 2026-11-13): the 20e4 float depth targets (D24FS8) as 24-bit unorm with "
                    "stencil instead of 32-bit float with stencil: half the depth/stencil bytes. In TW2's depth range "
                    "(0.1 to 1) the unorm is at least as fine as the console's 20e4 float")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace renut::gpu {

namespace {
bool NativeFormats() { return IsDeko3D() && REXCVAR_GET(tw2de_deko3d_native_formats); }
}  // namespace

plume::RenderFormat ColorTargetFormat(GpuColorFormat format) {
  switch (format) {
  case GpuColorFormat::Fmt8_8_8_8:
  case GpuColorFormat::Fmt8_8_8_8_Gamma:
    return plume::RenderFormat::R8G8B8A8_UNORM;
  case GpuColorFormat::Fmt2_10_10_10:
    return NativeFormats() ? plume::RenderFormat::R10G10B10A2_UNORM : plume::RenderFormat::R16G16B16A16_UNORM;
  case GpuColorFormat::Fmt2_10_10_10_Float:
  case GpuColorFormat::Fmt16_16_16_16_Float:
    return plume::RenderFormat::R16G16B16A16_FLOAT;
  case GpuColorFormat::Fmt16_16:
    return plume::RenderFormat::R16G16_SNORM;
  case GpuColorFormat::Fmt16_16_16_16:
    return plume::RenderFormat::R16G16B16A16_SNORM;
  case GpuColorFormat::Fmt16_16_Float:
    return plume::RenderFormat::R16G16_FLOAT;
  case GpuColorFormat::Fmt32_Float:
    return plume::RenderFormat::R32_FLOAT;
  case GpuColorFormat::Fmt32_32_Float:
    return plume::RenderFormat::R32G32_FLOAT;
  default:
    return plume::RenderFormat::R8G8B8A8_UNORM;
  }
}

plume::RenderFormat DepthTargetFormat() {
  // Both Xenos depth formats (24-bit unorm and 20e4 float) fit in 32-bit float
  // depth. (Stale comment corrected work766: plume does offer D24_UNORM_S8_UINT;
  // it is simply not the default on Vulkan, see Depth24VulkanOn below.)
  return plume::RenderFormat::D32_FLOAT_S8_UINT;
}

// work766: D24_UNORM_S8_UINT (4 B/px) depth targets on Vulkan, OPT-IN only
// (tw2-depth24-vulkan.txt, default OFF: head behaviour byte-identical without
// it). Today both DepthTargetFormat(u32) branches below are IsDeko3D()-gated,
// so Android depth is always D32_FLOAT_S8_UINT (8 B/px, 24 bits padding) even
// though the cvars default true and the Switch build of this same game
// measured GPU 39.1 -> 35.5 ms for the change (cvar comment above). The
// opt-in additionally requires the driver to report D24S8 attachment+sampled
// +transfer support (plume capability, queried at device creation); without
// it the verdict latches to the D32 fallback and says so in the log, so a
// silent fallback can never masquerade as a null A/B. The verdict is only
// latched once a device exists: a call before device creation falls back
// for that call without poisoning the latch.
bool Depth24VulkanOn() {
  static const bool opt_in = TW2_FlagFilePresent("tw2-depth24-vulkan.txt");
  if (!opt_in || !IsVulkan())
    return false;
  static std::atomic<int> verdict{-1};  // -1 unknown, 0 fallback, 1 engaged
  int known = verdict.load(std::memory_order_relaxed);
  if (known >= 0)
    return known == 1;
  plume::RenderDevice *device = Video::Device();
  if (!device)
    return false;
  // work792: with tw2-msaa-on.txt the host depth count can reach 2/4/8
  // (surfaces.cpp SampleCount: guest 1/2/4, wanted from the 4x flag and
  // tw2de_msaa_samples); engaging D24 at a count the driver does not list
  // for it fails image creation, so that combination falls back whole
  // (clamping depth alone would mismatch the colour attachments).
  const auto &caps = device->getCapabilities();
  uint32_t required_samples = 1;
  if (TW2_FlagFilePresent("tw2-msaa-on.txt") && !REXCVAR_GET(tw2de_diag_msaa_off)) {
    const int32_t v = REXCVAR_GET(tw2de_msaa_samples);
    const uint32_t wanted = std::max(TW2_FlagFilePresent("tw2-msaa-4x.txt") ? 4u : 2u,
                                     v >= 8 ? 8u : v >= 4 ? 4u : 2u);
    required_samples = 1u | std::max(2u, wanted) | std::max(4u, wanted);
  }
  const bool samples_ok = (caps.depth24SampleCounts & required_samples) == required_samples;
  const bool supported = caps.depth24UnormS8 && samples_ok;
  int expected = -1;
  if (verdict.compare_exchange_strong(expected, supported ? 1 : 0, std::memory_order_relaxed)) {
    // work792: name the cvar gates too, so the line never claims 4 B/px
    // while tw2de_deko3d_depth24 / _depth_f24_unorm keep targets D32.
    char line[256];
    std::snprintf(line, sizeof(line),
                  "[depth766] tw2-depth24-vulkan.txt ON: driver D24_UNORM_S8_UINT %s, "
                  "sample counts %u (required %u): %s (depth24 cvar %d, f24-unorm cvar %d)",
                  caps.depth24UnormS8 ? "attachment+sampled-linear+transfer" : "unsupported",
                  caps.depth24SampleCounts, required_samples,
                  supported && tw2de::renut_gpu::Depth24On()
                      ? "depth targets are 4 B/px"
                      : "falling back to D32_FLOAT_S8_UINT",
                  tw2de::renut_gpu::Depth24On() ? 1 : 0, DepthF24UnormOn() ? 1 : 0);
    TW2_PortLog(line);
  }
  return supported;
}

// TW2 (2026-11-13, tw2de_deko3d_depth_f24_unorm): the 20e4 float depth (D24FS8) as a 24-bit unorm host target too.
// TW2 keeps its scene depth in [0.1, 1] (viewport z scale -0.9, offset 1: near 1, far 0.1): there the 20e4 format's
// step is 2^-24 (below 0.125) to 2^-21 (above 0.5), never finer than the unorm's 2^-24, so a Z24S8 target resolves
// depth at least as finely as the console does, in half the bytes of ZF32_X24S8 (every depth and stencil test and
// write of the main pass, the light volumes' stencil passes and the depth resolve).
bool DepthF24UnormOn() {
  static const bool on = REXCVAR_GET(tw2de_deko3d_depth_f24_unorm);
  return on;
}

plume::RenderFormat DepthTargetFormat(u32 d3d_format) {
  // work766: the Vulkan opt-in joins the deko3d gate; cvar semantics unchanged.
  const bool depth24_backend = IsDeko3D() || Depth24VulkanOn();
  if ((d3d_format & 0x3F) == u32(GpuTextureFormat::Fmt24_8_Float) && depth24_backend &&
      tw2de::renut_gpu::Depth24On() && DepthF24UnormOn())
    return plume::RenderFormat::D24_UNORM_S8_UINT;
  // tw2de (2026-10-19, tw2de_deko3d_depth24): the Xenos stores D24S8 depth as 24-bit unorm; a host Z24S8 target
  // holds the same values (a resolve or a fetch gives the unorm as a float, as the Xenos's does) in half the bytes of
  // D32_FLOAT_S8_UINT. The 20e4 float format (D24FS8) has no host equivalent and stays 32-bit float.
  if ((d3d_format & 0x3F) == u32(GpuTextureFormat::Fmt24_8) && depth24_backend &&
      tw2de::renut_gpu::Depth24On())
    return plume::RenderFormat::D24_UNORM_S8_UINT;
  return DepthTargetFormat();
}

plume::RenderBlend ConvertBlendFactor(u32 factor) {
  switch (static_cast<D3DBlend>(factor)) {
  case D3DBlend::Zero:
    return plume::RenderBlend::ZERO;
  case D3DBlend::One:
    return plume::RenderBlend::ONE;
  case D3DBlend::SrcColor:
    return plume::RenderBlend::SRC_COLOR;
  case D3DBlend::InvSrcColor:
    return plume::RenderBlend::INV_SRC_COLOR;
  case D3DBlend::SrcAlpha:
    return plume::RenderBlend::SRC_ALPHA;
  case D3DBlend::InvSrcAlpha:
    return plume::RenderBlend::INV_SRC_ALPHA;
  case D3DBlend::DestColor:
    return plume::RenderBlend::DEST_COLOR;
  case D3DBlend::InvDestColor:
    return plume::RenderBlend::INV_DEST_COLOR;
  case D3DBlend::DestAlpha:
    return plume::RenderBlend::DEST_ALPHA;
  case D3DBlend::InvDestAlpha:
    return plume::RenderBlend::INV_DEST_ALPHA;
  case D3DBlend::BlendFactor:
  case D3DBlend::ConstantAlpha:
    return plume::RenderBlend::BLEND_FACTOR;
  case D3DBlend::InvBlendFactor:
  case D3DBlend::InvConstantAlpha:
    return plume::RenderBlend::INV_BLEND_FACTOR;
  case D3DBlend::SrcAlphaSat:
    return plume::RenderBlend::SRC_ALPHA_SAT;
  default:
    return plume::RenderBlend::ONE;
  }
}

plume::RenderBlendOperation ConvertBlendOp(u32 op) {
  switch (static_cast<D3DBlendOp>(op)) {
  case D3DBlendOp::Subtract:
    return plume::RenderBlendOperation::SUBTRACT;
  case D3DBlendOp::Min:
    return plume::RenderBlendOperation::MIN;
  case D3DBlendOp::Max:
    return plume::RenderBlendOperation::MAX;
  case D3DBlendOp::RevSubtract:
    return plume::RenderBlendOperation::REV_SUBTRACT;
  case D3DBlendOp::Add:
  default:
    return plume::RenderBlendOperation::ADD;
  }
}

plume::RenderComparisonFunction ConvertCompareFunction(u32 func) {
  switch (static_cast<D3DCmpFunc>(func & 7)) {
  case D3DCmpFunc::Never:
    return plume::RenderComparisonFunction::NEVER;
  case D3DCmpFunc::Less:
    return plume::RenderComparisonFunction::LESS;
  case D3DCmpFunc::Equal:
    return plume::RenderComparisonFunction::EQUAL;
  case D3DCmpFunc::LessEqual:
    return plume::RenderComparisonFunction::LESS_EQUAL;
  case D3DCmpFunc::Greater:
    return plume::RenderComparisonFunction::GREATER;
  case D3DCmpFunc::NotEqual:
    return plume::RenderComparisonFunction::NOT_EQUAL;
  case D3DCmpFunc::GreaterEqual:
    return plume::RenderComparisonFunction::GREATER_EQUAL;
  case D3DCmpFunc::Always:
  default:
    return plume::RenderComparisonFunction::ALWAYS;
  }
}

plume::RenderStencilOp ConvertStencilOp(u32 op) {
  switch (static_cast<D3DStencilOp>(op & 7)) {
  case D3DStencilOp::Zero:
    return plume::RenderStencilOp::ZERO;
  case D3DStencilOp::Replace:
    return plume::RenderStencilOp::REPLACE;
  case D3DStencilOp::IncrSat:
    return plume::RenderStencilOp::INCREMENT_AND_CLAMP;
  case D3DStencilOp::DecrSat:
    return plume::RenderStencilOp::DECREMENT_AND_CLAMP;
  case D3DStencilOp::Invert:
    return plume::RenderStencilOp::INVERT;
  case D3DStencilOp::Incr:
    return plume::RenderStencilOp::INCREMENT_AND_WRAP;
  case D3DStencilOp::Decr:
    return plume::RenderStencilOp::DECREMENT_AND_WRAP;
  case D3DStencilOp::Keep:
  default:
    return plume::RenderStencilOp::KEEP;
  }
}

TextureFormatInfo GetTextureFormatInfo(GpuTextureFormat format, bool is_signed) {
  using F = plume::RenderFormat;
  using C = TexelConversion;
  auto plain = [](F host, u32 bytes) {
    return TextureFormatInfo{host, C::Copy, 1, bytes, bytes, false};
  };
  auto expand = [](F host, C conversion, u32 guest_bytes, u32 host_bytes) {
    return TextureFormatInfo{host, conversion, 1, guest_bytes, host_bytes, false};
  };
  auto bc = [](F host, u32 bytes) { return TextureFormatInfo{host, C::Copy, 4, bytes, bytes, true}; };

  using T = GpuTextureFormat;
  switch (format) {
  case T::Fmt8:
  case T::Fmt8_A:
  case T::Fmt8_B:
    return plain(is_signed ? F::R8_SNORM : F::R8_UNORM, 1);
  case T::Fmt8_8:
    return plain(is_signed ? F::R8G8_SNORM : F::R8G8_UNORM, 2);
  case T::Fmt8_8_8_8:
  case T::Fmt8_8_8_8_A:
  case T::Fmt8_8_8_8_As16_16_16_16:
    return plain(is_signed ? F::R8G8B8A8_SNORM : F::R8G8B8A8_UNORM, 4);
  // tw2de (2026-10-25, tw2de_deko3d_native_formats): the unsigned ones as the GPU's own formats, the guest's words
  // copied (the signed ones as before: the expansion makes them unsigned too).
  case T::Fmt1_5_5_5:
    return NativeFormats() && !is_signed ? plain(F::R5G5B5A1_UNORM, 2) : expand(F::R8G8B8A8_UNORM, C::R5G5B5A1, 2, 4);
  case T::Fmt5_6_5:
    return NativeFormats() && !is_signed ? plain(F::R5G6B5_UNORM, 2) : expand(F::R8G8B8A8_UNORM, C::R5G6B5, 2, 4);
  // tw2de (2026-12-23, batch 2a D5): the easy missing formats. 6_5_5 expands like 5_6_5 (first named
  // component in the lowest bits, as every packed format here); the Edram variants sample as their plain
  // counterparts (the EDRAM layout is the resolve's, the stored texels are 16-bit components).
  case T::Fmt6_5_5:
    return expand(F::R8G8B8A8_UNORM, C::R6G5B5, 2, 4);
  case T::Fmt16_16_Edram:
    return plain(is_signed ? F::R16G16_SNORM : F::R16G16_UNORM, 4);
  case T::Fmt16_16_16_16_Edram:
    return plain(is_signed ? F::R16G16B16A16_SNORM : F::R16G16B16A16_UNORM, 8);
  case T::Fmt4_4_4_4:
    return NativeFormats() && !is_signed ? plain(F::R4G4B4A4_UNORM, 2) : expand(F::R8G8B8A8_UNORM, C::R4G4B4A4, 2, 4);
  case T::Fmt2_10_10_10:
  case T::Fmt2_10_10_10_As16_16_16_16:
    return NativeFormats() && !is_signed ? plain(F::R10G10B10A2_UNORM, 4)
                                         : expand(F::R16G16B16A16_UNORM, C::R10G10B10A2, 4, 8);
  case T::Fmt11_11_10:
  case T::Fmt11_11_10_As16_16_16_16:
    return expand(F::R16G16B16A16_UNORM, C::R11G11B10, 4, 8);
  case T::Fmt10_11_11:
  case T::Fmt10_11_11_As16_16_16_16:
    return expand(F::R16G16B16A16_UNORM, C::R10G11B11, 4, 8);
  case T::FmtDXT1:
  case T::FmtDXT1_As16_16_16_16:
    return bc(F::BC1_UNORM, 8);
  case T::FmtDXT2_3:
  case T::FmtDXT2_3_As16_16_16_16:
    return bc(F::BC2_UNORM, 16);
  case T::FmtDXT4_5:
  case T::FmtDXT4_5_As16_16_16_16:
    return bc(F::BC3_UNORM, 16);
  case T::FmtDXT5A:
    return bc(F::BC4_UNORM, 8);
  case T::FmtDXN:
    return bc(F::BC5_UNORM, 16);
  case T::FmtCTX1: {
    TextureFormatInfo info{F::R8G8_UNORM, C::CTX1, 4, 8, 4 * 4 * 2, false};
    info.decoded_blocks = true;
    return info;
  }
  case T::Fmt24_8:
    return expand(F::R32_FLOAT, C::Depth24, 4, 4);
  case T::Fmt24_8_Float: {
    // tw2de (2026-12-27, build 618 exposure/shadow audit; build 622 DEFAULT
    // ON, same-APK escape tw2-no-depth24-float.txt, restart to toggle): the
    // high 24 bits are 20e4 float depth (depth_resolve.hlsli encodes it so,
    // param0), but this path decoded them as unorm (v>>8)/0xFFFFFF --
    // monotonic, wrong scale (0.5 -> 0.875, 0.1 -> 0.725), so a guest-memory
    // upload of a D24FS8 texture (alias/composite miss) compares and
    // reconstructs at the wrong depth. The decode is the exact inverse of
    // the resolve encode; tw2-exposure-shadow.txt now only gates the census
    // log in draw.cpp.
    static const bool depth24_float = !TW2_FlagFilePresent("tw2-no-depth24-float.txt");
    return expand(F::R32_FLOAT, depth24_float ? C::Depth24Float : C::Depth24, 4, 4);
  }
  case T::Fmt16:
  case T::Fmt16_Expand:
    return plain(is_signed ? F::R16_SNORM : F::R16_UNORM, 2);
  case T::Fmt16_16:
  case T::Fmt16_16_Expand:
    return plain(is_signed ? F::R16G16_SNORM : F::R16G16_UNORM, 4);
  case T::Fmt16_16_16_16:
  case T::Fmt16_16_16_16_Expand:
    return plain(is_signed ? F::R16G16B16A16_SNORM : F::R16G16B16A16_UNORM, 8);
  case T::Fmt16_Float:
    return plain(F::R16_FLOAT, 2);
  case T::Fmt16_16_Float:
    return plain(F::R16G16_FLOAT, 4);
  case T::Fmt16_16_16_16_Float:
    return plain(F::R16G16B16A16_FLOAT, 8);
  case T::Fmt32_Float:
    return plain(F::R32_FLOAT, 4);
  case T::Fmt32_32_Float:
    return plain(F::R32G32_FLOAT, 8);
  case T::Fmt32_32_32_32_Float:
    return plain(F::R32G32B32A32_FLOAT, 16);
  // tw2de (2026-12-23, batch 5a G7): the formats that bound the black null slot.
  // DXT3A is explicit 4-bit values, not BC4 (endpoints + indices decode to noise);
  // one component, replicated into every shader component by the view swizzle
  // (textures.cpp SwizzleMapping), so R8_UNORM is enough. The Fmt32 family is
  // 32-bit fixed point: expanded to float (unsigned v/2^32-1, all-signed
  // clamp(v/2^31-1)); mixed-sign patterns take the unsigned form, as is_signed is
  // all-or-nothing today (the G8 census shows whether that ever engages).
  case T::FmtDXT3A: {
    TextureFormatInfo info{F::R8_UNORM, C::DXT3A, 4, 8, 16, false};
    info.decoded_blocks = true;
    return info;
  }
  case T::Fmt32:
    return expand(F::R32_FLOAT, is_signed ? C::Fixed32x1Signed : C::Fixed32x1, 4, 4);
  case T::Fmt32_32:
    return expand(F::R32G32_FLOAT, is_signed ? C::Fixed32x2Signed : C::Fixed32x2, 8, 8);
  case T::Fmt32_32_32_32:
    return expand(F::R32G32B32A32_FLOAT, is_signed ? C::Fixed32x4Signed : C::Fixed32x4, 16, 16);
  case T::Fmt32_32_32_Float:
    return expand(F::R32G32B32A32_FLOAT, C::Float32x3, 12, 16);
  default:
    return {};
  }
}

namespace {

inline uint8_t Expand(uint32_t value, uint32_t bits) {
  const uint32_t max = (1u << bits) - 1;
  return uint8_t((value * 255u + max / 2) / max);
}

inline uint16_t Expand16(uint32_t value, uint32_t bits) {
  const uint32_t max = (1u << bits) - 1;
  return uint16_t((uint64_t(value) * 65535u + max / 2) / max);
}

} // namespace

void ConvertTexels(TexelConversion conversion, const uint8_t *src, uint8_t *dst, uint32_t count) {
  // Xenos packs the first component in the lowest bits; the host formats put
  // it first in memory, so components are kept in XYZW order and the fetch
  // constant's swizzle is applied by the texture view.
  switch (conversion) {
  case TexelConversion::Copy:
    break;
  case TexelConversion::R5G6B5:
    for (uint32_t i = 0; i < count; ++i, src += 2, dst += 4) {
      uint16_t v;
      std::memcpy(&v, src, 2);
      dst[0] = Expand(v & 0x1F, 5);
      dst[1] = Expand((v >> 5) & 0x3F, 6);
      dst[2] = Expand((v >> 11) & 0x1F, 5);
      dst[3] = 0xFF;
    }
    break;
  case TexelConversion::R6G5B5:
    for (uint32_t i = 0; i < count; ++i, src += 2, dst += 4) {
      uint16_t v;
      std::memcpy(&v, src, 2);
      dst[0] = Expand(v & 0x3F, 6);
      dst[1] = Expand((v >> 6) & 0x1F, 5);
      dst[2] = Expand((v >> 11) & 0x1F, 5);
      dst[3] = 0xFF;
    }
    break;
  case TexelConversion::R5G5B5A1:
    for (uint32_t i = 0; i < count; ++i, src += 2, dst += 4) {
      uint16_t v;
      std::memcpy(&v, src, 2);
      dst[0] = Expand(v & 0x1F, 5);
      dst[1] = Expand((v >> 5) & 0x1F, 5);
      dst[2] = Expand((v >> 10) & 0x1F, 5);
      dst[3] = (v & 0x8000) ? 0xFF : 0x00;
    }
    break;
  case TexelConversion::R4G4B4A4:
    for (uint32_t i = 0; i < count; ++i, src += 2, dst += 4) {
      uint16_t v;
      std::memcpy(&v, src, 2);
      dst[0] = Expand(v & 0xF, 4);
      dst[1] = Expand((v >> 4) & 0xF, 4);
      dst[2] = Expand((v >> 8) & 0xF, 4);
      dst[3] = Expand((v >> 12) & 0xF, 4);
    }
    break;
  case TexelConversion::R10G10B10A2:
  case TexelConversion::R11G11B10:
  case TexelConversion::R10G11B11: {
    uint32_t bits[4];
    if (conversion == TexelConversion::R10G10B10A2) {
      bits[0] = 10, bits[1] = 10, bits[2] = 10, bits[3] = 2;
    } else if (conversion == TexelConversion::R11G11B10) {
      bits[0] = 11, bits[1] = 11, bits[2] = 10, bits[3] = 0;
    } else {
      bits[0] = 10, bits[1] = 11, bits[2] = 11, bits[3] = 0;
    }
    for (uint32_t i = 0; i < count; ++i, src += 4, dst += 8) {
      uint32_t v;
      std::memcpy(&v, src, 4);
      uint16_t out[4];
      uint32_t shift = 0;
      for (uint32_t c = 0; c < 4; ++c) {
        if (!bits[c]) {
          out[c] = 0xFFFF;
          continue;
        }
        out[c] = Expand16((v >> shift) & ((1u << bits[c]) - 1), bits[c]);
        shift += bits[c];
      }
      std::memcpy(dst, out, 8);
    }
    break;
  }
  case TexelConversion::Depth24:
    for (uint32_t i = 0; i < count; ++i, src += 4, dst += 4) {
      uint32_t v;
      std::memcpy(&v, src, 4);
      const float depth = float(v >> 8) / float(0xFFFFFF);
      std::memcpy(dst, &depth, 4);
    }
    break;
  case TexelConversion::Depth24Float:
    // Inverse of depth_resolve.hlsli's 20e4 encode (param0): below 2^-14
    // the bits are depth * 2^34; above, exponent-112 in the top 4 bits and
    // the top 20 mantissa bits below it.
    for (uint32_t i = 0; i < count; ++i, src += 4, dst += 4) {
      uint32_t v;
      std::memcpy(&v, src, 4);
      const uint32_t bits = v >> 8;
      float depth;
      if (bits < (1u << 20)) {
        depth = float(bits) / 17179869184.0f;  // 2^34
      } else {
        const uint32_t fbits = (((bits >> 20) + 112u) << 23) | ((bits & 0xFFFFFu) << 3);
        std::memcpy(&depth, &fbits, 4);
      }
      std::memcpy(dst, &depth, 4);
    }
    break;
  case TexelConversion::Fixed32x1:
  case TexelConversion::Fixed32x2:
  case TexelConversion::Fixed32x4:
  case TexelConversion::Fixed32x1Signed:
  case TexelConversion::Fixed32x2Signed:
  case TexelConversion::Fixed32x4Signed: {
    // tw2de (batch 5a G7): >2^24 integers lose low bits in float32, inherent to the
    // float fetch path and strictly better than the black null these bound before.
    const uint32_t components = conversion == TexelConversion::Fixed32x1 ||
                                        conversion == TexelConversion::Fixed32x1Signed
                                    ? 1
                                    : conversion == TexelConversion::Fixed32x2 ||
                                              conversion == TexelConversion::Fixed32x2Signed
                                          ? 2
                                          : 4;
    const bool is_signed = conversion == TexelConversion::Fixed32x1Signed ||
                           conversion == TexelConversion::Fixed32x2Signed ||
                           conversion == TexelConversion::Fixed32x4Signed;
    for (uint32_t i = 0; i < count; ++i) {
      for (uint32_t c = 0; c < components; ++c, src += 4, dst += 4) {
        uint32_t v;
        std::memcpy(&v, src, 4);
        float f;
        if (is_signed) {
          f = float(int32_t(v)) / 2147483647.0f;
          f = f < -1.0f ? -1.0f : f > 1.0f ? 1.0f : f;
        } else {
          f = float(double(v) / 4294967295.0);
        }
        std::memcpy(dst, &f, 4);
      }
    }
    break;
  }
  case TexelConversion::Float32x3:
    for (uint32_t i = 0; i < count; ++i, src += 12, dst += 16) {
      std::memcpy(dst, src, 12);
      const float one = 1.0f;
      std::memcpy(dst + 12, &one, 4);
    }
    break;
  case TexelConversion::CTX1:
  case TexelConversion::DXT3A:
  case TexelConversion::Unsupported:
    break;
  }
}

void DecodeBlockRow(TexelConversion conversion, const uint8_t *src, uint8_t *dst, uint32_t count,
                    uint32_t dst_row_pitch) {
  if (conversion == TexelConversion::DXT3A) {
    // tw2de (2026-12-23, batch 5a G7): explicit 4-bit values in BC2-alpha order
    // (each 16-bit row holds texel x in nibble x, LSB first: byte (y*4+x)/2, low
    // nibble first), expanded by bit replication (nibble * 17). The upload's endian
    // swap has already run (8in16 for DXT fetches, as for the BC formats uploaded
    // as Copy), so the block here is in the standard layout this reads.
    for (uint32_t b = 0; b < count; ++b, src += 8) {
      for (uint32_t y = 0; y < 4; ++y) {
        uint8_t *out = dst + size_t(y) * dst_row_pitch + size_t(b) * 4;
        for (uint32_t x = 0; x < 4; ++x) {
          const uint8_t byte = src[(y * 4 + x) / 2];
          const uint32_t nibble = (x & 1) ? byte >> 4 : byte & 0xF;
          out[x] = uint8_t(nibble * 17);
        }
      }
    }
    return;
  }
  if (conversion != TexelConversion::CTX1)
    return;
  // CTX1, as the game's own encoder writes it (EncodeBlockCTX1, 0x828D1580):
  // two endpoints A and B of two components, then a 2-bit palette entry per
  // texel, one byte per row, texel x in bits 2x. Entries 0 and 1 are A and B,
  // 2 and 3 its 168:88 and 88:168 blends of them. In memory the block is
  // A.x A.y B.x B.y and rows 1 0 3 2; the fetch's 8in16 swap (applied before
  // this) leaves A.y A.x B.y B.x and rows 0 to 3.
  for (uint32_t b = 0; b < count; ++b, src += 8) {
    const uint8_t a[2] = {src[1], src[0]};
    const uint8_t e[2] = {src[3], src[2]};
    uint8_t palette[4][2];
    for (uint32_t c = 0; c < 2; ++c) {
      palette[0][c] = a[c];
      palette[1][c] = e[c];
      palette[2][c] = uint8_t((168u * a[c] + 88u * e[c] + 128u) >> 8);
      palette[3][c] = uint8_t((88u * a[c] + 168u * e[c] + 128u) >> 8);
    }
    for (uint32_t y = 0; y < 4; ++y) {
      const uint8_t row = src[4 + y];
      uint8_t *out = dst + size_t(y) * dst_row_pitch + size_t(b) * 4 * 2;
      for (uint32_t x = 0; x < 4; ++x) {
        const uint8_t *entry = palette[(row >> (2 * x)) & 3];
        out[x * 2 + 0] = entry[0];
        out[x * 2 + 1] = entry[1];
      }
    }
  }
}

// tw2de (2026-11-06): eight bytes at a time (the texture uploads' untile swaps every byte of a DXT level 8in16, one
// byte pair at a time before); the same bytes in the same places, the tail as before. src and dst may be the same.
void SwapEndian(u32 endian, const void *src, void *dst, size_t bytes) {
  const auto *s = static_cast<const uint8_t *>(src);
  auto *d = static_cast<uint8_t *>(dst);
  size_t i = 0;
#if defined(__aarch64__)
  // TW2 (2026-11-12, stock clocks): 64 bytes a turn with NEON byte reversals (the same bytes as the 8-byte loops
  // below, which finish the tail): SwapEndian was 5.6% of a core in the prologue (vertex / index / texture copies).
  if ((endian & 3) != 0) {
    for (; i + 64 <= bytes; i += 64) {
      uint8x16_t v0 = vld1q_u8(s + i), v1 = vld1q_u8(s + i + 16), v2 = vld1q_u8(s + i + 32), v3 = vld1q_u8(s + i + 48);
      switch (endian & 3) {
      case 1:  // 8in16
        v0 = vrev16q_u8(v0); v1 = vrev16q_u8(v1); v2 = vrev16q_u8(v2); v3 = vrev16q_u8(v3);
        break;
      case 2:  // 8in32
        v0 = vrev32q_u8(v0); v1 = vrev32q_u8(v1); v2 = vrev32q_u8(v2); v3 = vrev32q_u8(v3);
        break;
      default:  // 16in32
        v0 = vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v0)));
        v1 = vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v1)));
        v2 = vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v2)));
        v3 = vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(v3)));
        break;
      }
      vst1q_u8(d + i, v0); vst1q_u8(d + i + 16, v1); vst1q_u8(d + i + 32, v2); vst1q_u8(d + i + 48, v3);
    }
  }
#endif
  switch (endian & 3) {
  case 1:  // 8in16
    for (; i + 8 <= bytes; i += 8) {
      uint64_t v;
      std::memcpy(&v, s + i, 8);
      v = ((v & 0x00FF00FF00FF00FFull) << 8) | ((v >> 8) & 0x00FF00FF00FF00FFull);
      std::memcpy(d + i, &v, 8);
    }
    for (; i + 1 < bytes; i += 2) {
      const uint8_t a = s[i], b = s[i + 1];
      d[i] = b;
      d[i + 1] = a;
    }
    break;
  case 2:  // 8in32
    for (; i + 8 <= bytes; i += 8) {
      uint64_t v;
      std::memcpy(&v, s + i, 8);
      v = __builtin_bswap64(v);
      v = (v >> 32) | (v << 32);  // each 32-bit word swapped in place
      std::memcpy(d + i, &v, 8);
    }
    for (; i + 3 < bytes; i += 4) {
      uint32_t v;
      std::memcpy(&v, s + i, 4);
      v = __builtin_bswap32(v);
      std::memcpy(d + i, &v, 4);
    }
    break;
  case 3:  // 16in32
    for (; i + 8 <= bytes; i += 8) {
      uint64_t v;
      std::memcpy(&v, s + i, 8);
      v = ((v & 0x0000FFFF0000FFFFull) << 16) | ((v >> 16) & 0x0000FFFF0000FFFFull);
      std::memcpy(d + i, &v, 8);
    }
    for (; i + 3 < bytes; i += 4) {
      uint32_t v;
      std::memcpy(&v, s + i, 4);
      v = (v >> 16) | (v << 16);
      std::memcpy(d + i, &v, 4);
    }
    break;
  default:
    if (d != s)
      std::memmove(d, s, bytes);
    break;
  }
}

} // namespace renut::gpu
