#include "tw2_frame_capture.h"

#include <sys/stat.h>
#include <unistd.h>  // work928: unlink of the BMP temp on failure

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "tw2_log.h"

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
#include "renut_engine/gpu/tw2de_renut_capture.h"
#endif

namespace {

std::string g_files_dir;
std::atomic<bool> g_started{false};

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT

// 24-bit BMP, one pixel in 'step' of each axis, rows bottom-up and padded to four bytes: a format every phone can
// open without another app, and a quarter of the bytes of the frame at step 2.
bool WriteBmp(const std::string& path, const rex::ui::RawImage& image, uint32_t step) {
  const uint32_t width = image.width / step;
  const uint32_t height = image.height / step;
  if (width == 0 || height == 0 || image.data.empty())
    return false;
  const uint32_t row_bytes = width * 3;
  const uint32_t padding = (4 - (row_bytes % 4)) % 4;
  const uint32_t data_bytes = (row_bytes + padding) * height;
  // work928: write a temp and rename over the capture. Truncating
  // renut_frame.bmp in place meant a failed/torn write destroyed the
  // previous run's good capture and left a torn BMP that reads as
  // this run's frame.
  const std::string tmp_path = path + ".tmp";
  std::FILE* f = std::fopen(tmp_path.c_str(), "wb");
  if (!f)
    return false;
  uint8_t header[54] = {'B', 'M'};
  const uint32_t file_bytes = 54 + data_bytes;
  const uint32_t offset = 54;
  const uint32_t dib = 40;
  const uint16_t planes = 1, bits = 24;
  std::memcpy(header + 2, &file_bytes, 4);
  std::memcpy(header + 10, &offset, 4);
  std::memcpy(header + 14, &dib, 4);
  std::memcpy(header + 18, &width, 4);
  std::memcpy(header + 22, &height, 4);
  std::memcpy(header + 26, &planes, 2);
  std::memcpy(header + 28, &bits, 2);
  std::memcpy(header + 34, &data_bytes, 4);
  bool ok = std::fwrite(header, 1, sizeof(header), f) == sizeof(header);
  std::vector<uint8_t> row(row_bytes + padding, 0);
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* src = image.data.data() + size_t(y * step) * image.stride;
    for (uint32_t x = 0; x < width; ++x) {
      const uint8_t* p = src + size_t(x * step) * 4;
      row[x * 3 + 0] = p[2];  // BMP is BGR
      row[x * 3 + 1] = p[1];
      row[x * 3 + 2] = p[0];
    }
    ok = std::fwrite(row.data(), 1, row.size(), f) == row.size() && ok;
  }
  // work893: unchecked writes returned true on a full disk, so the log
  // claimed a frame was written when the BMP was torn/absent.
  if (std::fclose(f) != 0)
    ok = false;
  if (ok && std::rename(tmp_path.c_str(), path.c_str()) != 0)
    ok = false;
  if (!ok)
    ::unlink(tmp_path.c_str());
  return ok;
}

void CaptureLoop(std::string files_dir) {
  try {  // work969: detached diagnostic; a throw (BMP row alloc) terminated the process
  // A few seconds after the device exists, so the guest has had time to draw whatever it draws first.
  std::this_thread::sleep_for(std::chrono::seconds(8));
  rex::ui::RawImage image;
  bool ok = false;
  ok = renut::gpu::CaptureFrame(image, 1500);
  if (!ok) {
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Capture", "no frame was presented within the first 20 s; nothing captured");
    return;
  }
  uint32_t step = image.width > 720 ? 2 : 1;
  const std::string dir = files_dir + "/logs";
  ::mkdir(dir.c_str(), 0700);
  const std::string path = dir + "/renut_frame.bmp";
  // What the picture is worth in one number: the mean of the three channels over the whole frame. 0 is a black frame;
  // anything else is a picture that reached the present and was lost after it.
  double sum = 0;
  for (uint32_t y = 0; y < image.height; ++y) {
    const uint8_t* row = image.data.data() + size_t(y) * image.stride;
    for (uint32_t x = 0; x < image.width; ++x)
      sum += row[size_t(x) * 4] + row[size_t(x) * 4 + 1] + row[size_t(x) * 4 + 2];
  }
  const double mean = image.width && image.height ? sum / (3.0 * image.width * image.height) : 0.0;
  const bool written = WriteBmp(path, image, step);
  char line[320];
  std::snprintf(line, sizeof(line),
                "presented frame %ux%u, mean %.2f of 255 (%s), written %s as %ux%u%s", image.width, image.height, mean,
                mean < 1.0 ? "BLACK" : "not black", path.c_str(), image.width / step, image.height / step,
                written ? "" : " (the file could not be written)");
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Capture", "%s", line);
  } catch (...) {
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Capture", "capture threw; nothing captured");
  }
}

#endif

}  // namespace

namespace Tw2FrameCapture {

void SetFilesDir(const std::string& files_dir) { g_files_dir = files_dir; }

void StartAfterDevice() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_files_dir.empty() || g_started.load())
    return;
  // tw2de (2026-12-22, the 13:48 run): opt-in, and never by itself. The read-back waits for the GPU while the render
  // thread holds the state mutex, and on this phone that wait does not return: the 13:48 run froze at 5 fps with the
  // stall detector dumping every thread, and this thread's request was never served. The engine's own sampler has
  // been behind tw2-frame-readback.flag since 2026-12-18 for the same reason. Same gate here, one attempt, and the
  // log says why nothing was captured rather than pretending the frame was black.
  {
    struct stat st {};
    const std::string flag = g_files_dir + "/tw2-frame-readback.flag";
    if (::stat(flag.c_str(), &st) != 0) {
      Tw2Log::Write(ANDROID_LOG_INFO, "TW2Capture",
                    "no capture: %s is absent (the read-back stalls this phone's GPU wait)", flag.c_str());
      return;
    }
  }
  // work969: latch only once the flag is present and the thread
  // exists. Latching before the flag check meant a first start
  // without the flag refused every later start, and a creation
  // failure latched started while throwing into the caller.
  if (g_started.exchange(true))
    return;
  const std::string dir = g_files_dir;
  try {
    std::thread([dir] { CaptureLoop(dir); }).detach();
  } catch (...) {
    g_started.store(false);
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Capture", "could not create the capture thread");
  }
#endif
}

}  // namespace Tw2FrameCapture
