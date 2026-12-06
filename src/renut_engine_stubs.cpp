// The five engine sources whose inputs are Switch-only, stubbed so the renderer
// links without them. Each block names what is off; grep "DEBT" for the list.
//
// These are defined here rather than compiled out because their callers are in
// gpu/render/draw.cpp and gpu/backend/present.cpp, which this port does build.
// The headers are included so the compiler checks every signature against the
// real declaration instead of a hand-copied one.

#include "gpu/backend/achievement_popup.h"
#include "gpu/backend/compile_notice.h"
#include "gpu/nx_shaders/shader_scan.h"
#include "gpu/render/fsr1.h"
#include "cpu/tw2de_enhancements.h"
#include "cpu/tw2de_switch_buttons.h"
#include "gpu/render/fsr3.h"

// ---------------------------------------------------------------------------
// FSR 1 and FSR 3 (AMD upscalers).
//
// DEBT: no upscaling. The port renders at its own fixed size and the present
// pass copies the image as-is, which is the 540p low-settings target anyway.
// Turning either on later needs the shader blobs tw2de generates, which are not
// in this tree.
// ---------------------------------------------------------------------------
namespace renut::gpu {

bool Fsr1RcasRunLocked(HostSurface* surface) {
  (void)surface;
  return false;
}

bool Fsr3On() { return false; }

void Fsr3FrameStartLocked() {}

void Fsr3JitterNdc(float out[2]) {
  out[0] = 0.0f;
  out[1] = 0.0f;
}

uint32_t Fsr3DiagFlags() { return 0u; }

}  // namespace renut::gpu

// ---------------------------------------------------------------------------
// The "Compiling shaders" overlay and the achievement popup.
//
// DEBT: neither is drawn. The compile notice is informational only; the
// achievement popup means an unlocked achievement produces no on-screen banner
// (the SDK still records it). Both need the Switch back end's generated shader
// blobs, which this tree does not carry.
// ---------------------------------------------------------------------------
namespace renut::gpu::compile_notice {

void InitLocked(VideoState& s) { (void)s; }

void ShutdownLocked(VideoState& s) { (void)s; }

bool DrawLocked(VideoState& s, plume::RenderCommandList* cmd, uint32_t out_w, uint32_t out_h) {
  (void)s;
  (void)cmd;
  (void)out_w;
  (void)out_h;
  return false;
}

void NotePresentedLocked(VideoState& s, uint32_t image_index, bool notice_drawn) {
  (void)s;
  (void)image_index;
  (void)notice_drawn;
}

int32_t BottomLocked() { return 0; }

bool Active() { return false; }

}  // namespace renut::gpu::compile_notice

namespace renut::gpu::achievement_popup {

void InitLocked(VideoState& s) { (void)s; }

void ShutdownLocked(VideoState& s) { (void)s; }

bool DrawLocked(VideoState& s, plume::RenderCommandList* cmd, uint32_t out_w, uint32_t out_h, int32_t x,
                int32_t y, int32_t top) {
  (void)s;
  (void)cmd;
  (void)out_w;
  (void)out_h;
  (void)x;
  (void)y;
  (void)top;
  return false;
}

}  // namespace renut::gpu::achievement_popup

// ---------------------------------------------------------------------------
// The shader prepass scan (gpu/nx_shaders/shader_scan.cpp, which includes
// switch.h and so cannot be compiled here).
//
// DEBT: no prepass scan of the game file, so no shader cache is built ahead of
// play. Shaders are translated the first time the game uses them, which costs
// hitching on first sight of an effect, not correctness.
// ---------------------------------------------------------------------------
namespace renut::nxs {

ScanResult LoadPiece(const std::string& path, uint64_t at, uint8_t* mem, size_t n,
                     const std::atomic<bool>* cancel) {
  (void)path;
  (void)at;
  (void)mem;
  (void)n;
  (void)cancel;
  return ScanResult::kUnreadable;
}

bool ScanFileRange(const std::string& path, uint64_t begin, uint64_t end, const ContainerSink& sink,
                   ScanStats& stats, const std::atomic<bool>* cancel) {
  (void)path;
  (void)begin;
  (void)end;
  (void)sink;
  (void)stats;
  (void)cancel;
  return false;
}

bool ScanPiece(const std::string& path, uint64_t file_size, uint64_t piece_at, const uint8_t* data,
               size_t data_len, uint64_t begin, uint64_t end, const ContainerSink& sink,
               ScanStats& stats, const std::atomic<bool>* cancel) {
  (void)path;
  (void)file_size;
  (void)piece_at;
  (void)data;
  (void)data_len;
  (void)begin;
  (void)end;
  (void)sink;
  (void)stats;
  (void)cancel;
  return false;
}

}  // namespace renut::nxs

// ---------------------------------------------------------------------------
// tw2de app-level glue with no source in this tree.
//
// DEBT: three things are off.
//  - SwitchButtonsActive/SwitchButtonsPatch: tw2de rewrites the controller
//    pictures to the Switch's button glyphs. cpu/tw2de_switch_buttons.cpp is
//    excluded (it includes switch.h), so textures are uploaded unchanged. Cost:
//    the button prompts show the original PC/Xbox glyphs, which is what the
//    low-settings target wants anyway.
//  - CodegenChecksReport: the PC-side census of the generated code's self-checks
//    (tw2de_codegen_checks.cpp, not vendored). Cost: one "[enhancements]" log
//    line per 10 s report is missing; no runtime behaviour depends on it.
// ---------------------------------------------------------------------------
namespace tw2de {

bool SwitchButtonsActive() { return false; }

void SwitchButtonsPatch(uint8_t* data, uint32_t format, uint32_t width, uint32_t height, bool tiled) {
  (void)data;
  (void)format;
  (void)width;
  (void)height;
  (void)tiled;
}

void CodegenChecksReport(int seconds) { (void)seconds; }

}  // namespace tw2de
