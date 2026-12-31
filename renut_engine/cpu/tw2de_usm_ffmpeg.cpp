// TW2 (2026-11-12): the game's USM movies (CRI Sofdec: an MPEG-1 video stream and ADX audio) decoded by FFmpeg on the
// host instead of Sofdec's MPEG decoder in guest code, which took about 110 % of a core on two threads at 1280x720.
//
// What the game does (the console profile of the intro movie, and the code):
//   sub_828BA288(dec, sj, params)  decode one picture (its header already parsed): params +32/+36/+40 the output
//                                  planes Cb, Cr, Y (128-byte aligned), +44/+46 the chroma and luma pitches; copied to
//                                  dec+4976
//   -> sub_828C2290(dec, sj)       the picture's slices: one by one (dec+5416 = 0), or handed to a thread pool
//   -> sub_828C1FA0(dec, sj, out)  one slice: its header, then the macroblock decoder at dec+5084 (I / P / B)
// The bitstream is a CRI stream joint (sj): vtable +24 GetChunk(sj, line, max, &chunk), +28 UngetChunk(sj, line,
// &chunk), +32 PutChunk(sj, line, &chunk); a chunk is {pointer, length}; line 1 holds the data, line 0 takes what was
// consumed.
//
// Here (tw2de_usm_ffmpeg):
//   sub_828C2290  runs the slices one by one (the pool off for the call), and then hands the picture to FFmpeg;
//   sub_828C1FA0  takes the slice's bytes (from its start code to the next one) off the stream joint as Sofdec would
//                 have consumed them, without decoding them (mode 1), or lets Sofdec decode them too (mode 2, verify);
//   FFmpeg (mpeg2video, which decodes MPEG-1 too; AV_CODEC_FLAG_LOW_DELAY: every picture out at once, in decode
//   order, as the guest decodes it) gets the picture header and the slices, after the sequence header when one
//   precedes the picture; its planes are written over the guest's output planes (store cards marked: Renut's
//   texture copies of them).
// Mode 2 compares FFmpeg's picture with Sofdec's, plane by plane, and logs it ([usm] lines): which plane is which and
// how far apart the two decoders' pictures are (their IDCTs round differently: a few levels at most expected).
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/xmemory.h>

#include <atomic>
#include <cerrno>  // work837: AVERROR(EAGAIN) in FeedVideoChunk
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "src/tw2_audio_clock.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>  // work837: AVERROR
#include <libavutil/frame.h>
#include <libavutil/log.h>
}

REXCVAR_DEFINE_INT32(tw2de_usm_ffmpeg, 1, "tw2de",  // TW2 (2026-11-12): 1 by default after the intro movie's compare (mode 2: |Sofdec - FFmpeg| 0.01-0.03 a pixel) and run (CPU 216-243 % -> 49-71 %)
                     "TW2: the USM movies' MPEG video decoded by FFmpeg on the host: 0 Sofdec's decoder (guest code), "
                     "1 FFmpeg, 2 both, compared ([usm] log lines; Sofdec's picture is shown)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(tw2de_usm_planes, "UVY", "tw2de",
                      "TW2: which picture plane each of the guest's three output planes (params +32, +36, +40) is "
                      "(from tw2de_usm_ffmpeg 2's [usm] lines: +32 Cb, +36 Cr, +40 Y in the intro movie)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(tw2de_usm_black_incomplete, true, "tw2de",
                    "TW2: a movie picture that lost slices (a skipped movie's stream cut mid-picture) or that FFmpeg "
                    "marks as damaged is shown black instead of half decoded (with tw2de_usm_ffmpeg 1)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// tw2de (2026-12-20, the Android port): these three are not function entries in this image, so the generated tree has
// no __imp__ symbol for them and nothing to link against. Each sits inside a larger .pdata function:
//   0x828C1FA0  one slice          at +0x120 inside sub_828C1E80
//   0x828C2290  the picture's slices at +0xD8  inside sub_828C21B8
//   0x828BB068  the next start code at +0x790 inside sub_828BA8D8
// (0x828BA288, decode one picture, is at +0x2F0 inside sub_828B9F98.) They are called by address instead, and a call
// the runtime cannot resolve is skipped rather than trapping: in mode 1 the picture comes from FFmpeg, and these are
// the guest decoder's own bookkeeping around it.
void CallGuestAt(PPCContext &ctx, uint8_t *base, uint32_t address) {
  PPCFunc *f = rex::runtime::ResolveIndirectFunction(address);
  if (f != nullptr)
    f(ctx, base);
}

namespace {

constexpr uint32_t kDecPlanes = 4976 + 32;  // dec+4976: the 64 bytes of params
constexpr uint32_t kDecPitches = 4976 + 44;
constexpr uint32_t kDecChunk = 5288;
constexpr uint32_t kDecPool = 5416;
constexpr uint32_t kDecLastMb = 5204;
constexpr uint32_t kDecMbCount = 5216;
constexpr uint32_t kDecSliceErrors = 5408;

uint32_t Ld32(const uint8_t *base, uint32_t va) {
  uint32_t v;
  std::memcpy(&v, base + va, 4);
  return __builtin_bswap32(v);
}
uint16_t Ld16(const uint8_t *base, uint32_t va) {
  uint16_t v;
  std::memcpy(&v, base + va, 2);
  return __builtin_bswap16(v);
}
void St32(uint8_t *base, uint32_t va, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(base + va, &v, 4);
  rex::memory::MarkStoreCardsAt(base, va, 4);
}

struct Movie {
  std::mutex mutex;
  AVCodecContext *avctx = nullptr;
  AVPacket *packet = nullptr;
  AVFrame *frame = nullptr;
  bool have_sequence = false;
  std::vector<uint8_t> bytes;  // this picture's: [sequence header,] picture header, slices
  uint32_t slices = 0;
  bool header_found = false;
  bool unterminated = false;
  uint64_t pictures = 0, decoded = 0, failed = 0, compared = 0, blacked = 0;
  uint32_t width = 0, height = 0;  // the last picture's (BlackPlanes)
  // TW2 (2026-11-13, the user's report: a grey or purple frame when the first prologue movie starts or is skipped):
  // the reference pictures FFmpeg has of this stream (0-2), and when the last picture came. A new stream (a sequence
  // header after a pause) drops the old movie's references; a P picture without one, or a B picture without two (an
  // open GOP's leading B pictures at a movie's start), is drawn by FFmpeg against a grey stand-in or a picture of the
  // movie before: those are written black.
  uint32_t refs = 0;
  std::chrono::steady_clock::time_point last_picture{};
  uint64_t missing_refs = 0;
  uint64_t bad_sequences = 0;
};

std::mutex g_movies_mutex;
std::unordered_map<uint32_t, Movie *> g_movies;  // by the guest decoder's address; never freed (a few a game)

Movie &MovieFor(uint32_t dec) {
  std::lock_guard lock(g_movies_mutex);
  Movie *&m = g_movies[dec];
  if (!m)
    m = new Movie();
  return *m;
}

struct Current {
  uint32_t dec = 0;
  Movie *movie = nullptr;
  int mode = 0;
};
thread_local Current t_cur;

// The next start code (00 00 01 xx) in [p + from, p + n): its offset, or n.
uint32_t NextStartCode(const uint8_t *p, uint32_t from, uint32_t n) {
  for (uint32_t i = from; i + 3 < n; ++i)
    if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)
      return i;
  return n;
}

// A guest function through a pointer (the stream joint's vtable).
void CallGuest(PPCContext &ctx, uint8_t *base, uint32_t address) {
  PPCFunc *f = rex::runtime::ResolveIndirectFunction(address);
  f(ctx, base);
}

// Before the picture's first slice: its picture header, and the sequence header (and GOP header) before that when
// there is one, from the memory just before the slice (consumed a moment ago, still there).
void TakeHeaders(Movie &m, uint8_t *base, uint32_t slice_va) {
  constexpr uint32_t kBack = 4096;
  const uint32_t from = slice_va > kBack ? slice_va - kBack : 0;
  const uint8_t *p = base + from;
  const uint32_t n = slice_va - from;
  int64_t picture = -1, sequence = -1;
  for (int64_t i = int64_t(n) - 4; i >= 0; --i) {
    if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1)
      continue;
    if (picture < 0) {
      if (p[i + 3] == 0x00)
        picture = i;
      else if (p[i + 3] != 0xB5 && p[i + 3] != 0xB2)  // extensions and user data may follow the picture header
        break;
      continue;
    }
    if (p[i + 3] == 0xB3) {
      sequence = i;
      break;
    }
    if (p[i + 3] != 0xB8 && p[i + 3] != 0xB5 && p[i + 3] != 0xB2)  // GOP header, extensions, user data
      break;
  }
  if (picture < 0)
    return;
  // TW2 (2026-11-13): a sequence header found this way must be a sane one: the bytes before the slice are whatever the
  // stream buffer last held there, and a stale 00 00 01 B3 ("frame_rate_index 15 is invalid" in the log) made FFmpeg
  // drop its reference pictures (the grey frame of the user's report). Width and height not 0, aspect ratio code 1-4,
  // frame rate code 1-8; else only the picture header is taken.
  if (sequence >= 0) {
    const uint8_t *q = p + sequence + 4;
    const bool sane = sequence + 8 <= picture && ((q[0] << 4) | (q[1] >> 4)) != 0 &&
                      (((q[1] & 0xF) << 8) | q[2]) != 0 && (q[3] >> 4) >= 1 && (q[3] >> 4) <= 4 &&
                      (q[3] & 0xF) >= 1 && (q[3] & 0xF) <= 8;
    if (!sane) {
      if (m.bad_sequences++ < 8)
        REXLOG_INFO("[usm] a sequence header before a picture is not a sane one ({:02X} {:02X} {:02X} {:02X}): left out",
                    q[0], q[1], q[2], q[3]);
      sequence = -1;
    }
  }
  m.header_found = true;
  const int64_t start = sequence >= 0 ? sequence : picture;
  if (sequence >= 0)
    m.have_sequence = true;
  m.bytes.insert(m.bytes.end(), p + start, p + n);
}

// TW2 (2026-11-13): FFmpeg's messages. A picture decoded against a stand-in reference (mpegvideo.c ff_mpv_frame_start:
// "first frame is no keyframe" / "allocating dummy last picture": grey 0x80, the grey frame of the user's report)
// is marked for this thread's picture; FFmpeg's warnings and errors go to the log (the first 32).
thread_local bool t_stand_in_ref = false;
void AvLogCallback(void *, int level, const char *fmt, va_list vl) {
  if (!fmt)
    return;
  if (std::strstr(fmt, "no keyframe") || std::strstr(fmt, "dummy"))
    t_stand_in_ref = true;
  if (level > AV_LOG_WARNING)
    return;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) >= 32)
    return;
  char line[256];
  std::vsnprintf(line, sizeof(line), fmt, vl);
  size_t n = std::strlen(line);
  while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
    line[--n] = 0;
  REXLOG_INFO("[usm] FFmpeg: {}", line);
}

bool OpenDecoder(Movie &m) {
  if (m.avctx)
    return true;
  static std::once_flag log_once;
  std::call_once(log_once, [] { av_log_set_callback(AvLogCallback); });
  const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
  if (!codec)
    return false;
  m.avctx = avcodec_alloc_context3(codec);
  m.avctx->flags |= AV_CODEC_FLAG_LOW_DELAY;  // each picture out as it is decoded (the guest's order)
  m.avctx->thread_count = 1;
  if (avcodec_open2(m.avctx, codec, nullptr) < 0) {
    avcodec_free_context(&m.avctx);
    return false;
  }
  m.packet = av_packet_alloc();
  m.frame = av_frame_alloc();
  return true;
}

int PlaneIndex(char c) { return c == 'Y' ? 0 : c == 'U' ? 1 : c == 'V' ? 2 : -1; }

// 589: defined with the descriptor checks further down; declared here because the picture copy in FinishPicture needs
// it and sits above them.
int ClampRows(const char *what, uint32_t plane, uint32_t pitch, uint32_t a, uint32_t b, int rows);

// TW2 (2026-11-12): the guest's output planes black (luma 0, chroma 128) at the movie's last size: a picture FFmpeg
// could not decode (mode 1 only; Sofdec decoded nothing either) is black, not whatever the buffer held before.
void BlackPlanes(Movie &m, uint8_t *base, uint32_t dec) {
  if (!m.width || !m.height || !REXCVAR_GET(tw2de_usm_black_incomplete))
    return;
  const uint32_t pitch_c = Ld16(base, dec + kDecPitches), pitch_y = Ld16(base, dec + kDecPitches + 2);
  for (int g = 0; g < 3; ++g) {
    const uint32_t plane = Ld32(base, dec + kDecPlanes + uint32_t(g) * 4);
    const bool luma = g == 2;  // +32 Cb, +36 Cr, +40 Y
    const uint32_t pw = luma ? m.width : m.width / 2, ph = luma ? m.height : m.height / 2;
    const uint32_t pitch = luma ? pitch_y : pitch_c;
    if (!plane || pitch < pw)
      continue;
    for (uint32_t y = 0; y < ph; ++y)
      std::memset(base + plane + y * pitch, luma ? 0 : 128, pw);
    rex::memory::MarkStoreCardsAt(base, plane, pitch * ph);
  }
}

// FFmpeg's picture into the guest's planes (mode 1), or compared with them (mode 2).
void FinishPicture(Movie &m, uint8_t *base, uint32_t dec, int mode) {
  ++m.pictures;
  if (m.bytes.empty() || !m.slices || !m.header_found || !m.have_sequence || !OpenDecoder(m)) {
    ++m.failed;
    if (m.failed <= 8)
      REXLOG_WARN("[usm] {:08X}: picture {} not decoded by FFmpeg ({} slices, header {}, sequence {})", dec,
                  m.pictures, m.slices, m.header_found, m.have_sequence);
    if (mode == 1)
      BlackPlanes(m, base, dec);
    return;
  }
  {
    const auto now = std::chrono::steady_clock::now();
    const bool sequence_first = m.bytes.size() > 4 && m.bytes[0] == 0 && m.bytes[1] == 0 && m.bytes[2] == 1 &&
                                m.bytes[3] == 0xB3;
    if (sequence_first && m.last_picture.time_since_epoch().count() != 0 &&
        now - m.last_picture > std::chrono::milliseconds(250)) {
      avcodec_flush_buffers(m.avctx);
      m.refs = 0;
    }
    m.last_picture = now;
  }
  av_packet_unref(m.packet);
  if (av_new_packet(m.packet, int(m.bytes.size())) < 0)
    return;
  std::memcpy(m.packet->data, m.bytes.data(), m.bytes.size());
  int got = 0;
  t_stand_in_ref = false;
  if (avcodec_send_packet(m.avctx, m.packet) >= 0) {
    while (avcodec_receive_frame(m.avctx, m.frame) >= 0) {
      got = 1;
      break;  // one picture a packet (low delay)
    }
  }
  if (!got) {
    ++m.failed;
    if (m.failed <= 8)
      REXLOG_WARN("[usm] {:08X}: FFmpeg gave no picture for picture {} ({} bytes, {} slices)", dec, m.pictures,
                  m.bytes.size(), m.slices);
    if (mode == 1)
      BlackPlanes(m, base, dec);
    return;
  }
  ++m.decoded;
  const AVFrame *f = m.frame;
  const uint32_t planes[3] = {Ld32(base, dec + kDecPlanes), Ld32(base, dec + kDecPlanes + 4),
                              Ld32(base, dec + kDecPlanes + 8)};
  // +44 the chroma planes' pitch, +46 the luma plane's (mode 2's first run: 640 / 1280 at 1280x720)
  const uint32_t pitch_c = Ld16(base, dec + kDecPitches), pitch_y = Ld16(base, dec + kDecPitches + 2);
  const int w = f->width, h = f->height;
  m.width = uint32_t(w);
  m.height = uint32_t(h);
  if (mode == 2) {
    if (m.compared++ < 24) {
      // Every guest plane against every FFmpeg plane: the mean absolute difference over the top rows.
      std::string line;
      for (int g = 0; g < 3; ++g) {
        for (int k = 0; k < 3; ++k) {
          const int pw = k ? w / 2 : w, ph = k ? h / 2 : h;
          const uint32_t pitch = k ? pitch_c : pitch_y;
          const int rows = ph < 64 ? ph : 64;
          uint64_t sum = 0;
          for (int y = 0; y < rows; ++y) {
            const uint8_t *a = base + planes[g] + uint32_t(y) * pitch;
            const uint8_t *b = f->data[k] + y * f->linesize[k];
            for (int x = 0; x < pw; ++x)
              sum += uint32_t(a[x] > b[x] ? a[x] - b[x] : b[x] - a[x]);
          }
          line += fmt::format(" g{}-{}c {:.2f}", g, "YUV"[k], double(sum) / double(rows * pw));
        }
      }
      REXLOG_INFO("[usm] {:08X} picture {} type {} {}x{} pitches {}/{} planes {:08X} {:08X} {:08X}; {} bytes {} "
                  "slices{}; mean |Sofdec - FFmpeg| by plane:{}",
                  dec, m.pictures, int(f->pict_type), w, h, pitch_y, pitch_c, planes[0], planes[1], planes[2],
                  m.bytes.size(), m.slices, m.unterminated ? " (a slice ran to its chunk's end)" : "", line);
    }
    return;
  }
  // TW2 (2026-11-12, the user's report: a skipped movie's last frame shows up broken): a picture that lost slices (the
  // stream cut off mid-picture when a movie is skipped: fewer slices than macroblock rows) or that FFmpeg flags as
  // damaged is written black (tw2de_usm_black_incomplete) instead of a half-decoded picture.
  const uint32_t rows = uint32_t(h + 15) / 16;
  const bool damaged = f->decode_error_flags != 0 || (f->flags & AV_FRAME_FLAG_CORRUPT) != 0;
  bool missing_ref = t_stand_in_ref;
  if (f->pict_type == AV_PICTURE_TYPE_B) {
    missing_ref = missing_ref || m.refs < 2;
  } else {
    missing_ref = missing_ref || (f->pict_type != AV_PICTURE_TYPE_I && m.refs < 1);
    m.refs = m.refs < 2 ? m.refs + 1 : 2;
  }
  const bool incomplete = REXCVAR_GET(tw2de_usm_black_incomplete) && (m.slices < rows || damaged || missing_ref);
  if (incomplete && m.blacked++ < 16)
    REXLOG_INFO("[usm] {:08X}: picture {} (type {}) incomplete ({} of {} slices{}{}): shown black", dec, m.pictures,
                av_get_picture_type_char(f->pict_type), m.slices, rows, damaged ? ", FFmpeg: damaged" : "",
                missing_ref ? ", its reference pictures missing" : "");
  static const std::string order = [] {
    std::string s = REXCVAR_GET(tw2de_usm_planes);
    return s.size() == 3 ? s : std::string("UVY");
  }();
  for (int g = 0; g < 3; ++g) {
    const int k = PlaneIndex(order[g]);
    if (k < 0 || !planes[g])
      continue;
    const int pw = k ? w / 2 : w, ph = k ? h / 2 : h;
    const uint32_t pitch = k ? pitch_c : pitch_y;
    if (pitch < uint32_t(pw))
      continue;
    // 589: the guest surface may be shorter than the decoded frame (1280x672 against 1280x720), so the copy stops at
    // the next plane the decoder object names rather than running into guest memory the game owns.
    const int ph_used = ClampRows(k ? "chroma" : "luma", planes[g], pitch, planes[(g + 1) % 3], planes[(g + 2) % 3], ph);
    for (int y = 0; y < ph_used; ++y) {
      if (incomplete)  // black: luma 0, chroma 128
        std::memset(base + planes[g] + uint32_t(y) * pitch, k ? 128 : 0, size_t(pw));
      else
        std::memcpy(base + planes[g] + uint32_t(y) * pitch, f->data[k] + y * f->linesize[k], size_t(pw));
    }
    rex::memory::MarkStoreCardsAt(base, planes[g], pitch * uint32_t(ph_used));
  }
}

}  // namespace

// The picture's slices.
extern "C" REX_FUNC(sub_828C2290) {
  const int mode = REXCVAR_GET(tw2de_usm_ffmpeg);
  if (mode == 0) {
    CallGuestAt(ctx, base, 0x828C2290u);
    return;
  }
  const uint32_t dec = ctx.r3.u32;
  Movie &m = MovieFor(dec);
  std::lock_guard lock(m.mutex);
  m.bytes.clear();
  m.slices = 0;
  m.header_found = false;
  m.unterminated = false;
  t_cur = {dec, &m, mode};
  const uint32_t pool = Ld32(base, dec + kDecPool);
  St32(base, dec + kDecPool, 0);  // one by one, on this thread, through sub_828C1FA0 below
  CallGuestAt(ctx, base, 0x828C2290u);
  St32(base, dec + kDecPool, pool);
  t_cur = {};
  const uint64_t result = ctx.r3.u64;
  FinishPicture(m, base, dec, mode);
  ctx.r3.u64 = result;
}

// One slice.
extern "C" REX_FUNC(sub_828C1FA0) {
  const Current cur = t_cur;
  const uint32_t dec = ctx.r3.u32, sj = ctx.r4.u32, out = ctx.r5.u32;
  if (!cur.movie || cur.dec != dec) {
    CallGuestAt(ctx, base, 0x828C1FA0u);
    return;
  }
  Movie &m = *cur.movie;
  const uint32_t vtable = Ld32(base, sj);
  // The slice's bytes: GetChunk(sj, 1, max, &dec->chunk).
  ctx.r3.u64 = sj;
  ctx.r4.u64 = 1;
  ctx.r5.u64 = 0x7FFFFFFF;
  ctx.r6.u64 = dec + kDecChunk;
  CallGuest(ctx, base, Ld32(base, vtable + 24));
  const uint32_t ptr = Ld32(base, dec + kDecChunk), len = Ld32(base, dec + kDecChunk + 4);
  uint32_t end = len, next = 0;
  bool last = true;
  if (ptr && len >= 4) {
    end = NextStartCode(base + ptr, 4, len);
    if (end + 3 < len) {
      next = base[ptr + end + 3];
      last = !(next >= 0x01 && next <= 0xAF);
    } else {
      m.unterminated = true;
    }
    if (!m.slices)
      TakeHeaders(m, base, ptr);
    m.bytes.insert(m.bytes.end(), base + ptr, base + ptr + end);
    ++m.slices;
  }
  if (cur.mode == 2) {
    // Sofdec decodes it too: the chunk back as it was, then the original.
    const uint32_t r1 = ctx.r1.u32;
    ctx.r3.u64 = sj;
    ctx.r4.u64 = 1;
    ctx.r5.u64 = dec + kDecChunk;
    CallGuest(ctx, base, Ld32(base, vtable + 28));
    ctx.r1.u64 = r1;
    ctx.r3.u64 = dec;
    ctx.r4.u64 = sj;
    ctx.r5.u64 = out;
    CallGuestAt(ctx, base, 0x828C1FA0u);
    return;
  }
  // Consumed: {ptr, end} into line 0, the rest {ptr + end, len - end} back into line 1 (sub_828C3A98's split).
  const uint32_t r1 = ctx.r1.u32;
  ctx.r1.u64 = r1 - 128;  // a guest stack frame for the rest's chunk
  const uint32_t rest = ctx.r1.u32 + 80;
  St32(base, dec + kDecChunk, ptr);
  St32(base, dec + kDecChunk + 4, end);
  St32(base, rest, end < len ? ptr + end : 0);
  St32(base, rest + 4, len - end);
  ctx.r3.u64 = sj;
  ctx.r4.u64 = 0;
  ctx.r5.u64 = dec + kDecChunk;
  CallGuest(ctx, base, Ld32(base, vtable + 32));
  ctx.r3.u64 = sj;
  ctx.r4.u64 = 1;
  ctx.r5.u64 = rest;
  CallGuest(ctx, base, Ld32(base, vtable + 28));
  ctx.r3.u64 = sj;
  CallGuestAt(ctx, base, 0x828BB068u);  // as the macroblock decoder ends: the next start code looked at
  ctx.r1.u64 = r1;
  // The slice's results as Sofdec leaves them: no errors, the picture done after its last slice.
  St32(base, dec + kDecSliceErrors, 0);
  const uint32_t mbs = Ld32(base, dec + kDecMbCount);
  St32(base, dec + kDecLastMb, last ? mbs : mbs - 1);
  St32(base, out + 0, 0);
  St32(base, out + 4, 0);
  St32(base, out + 8, 0);
  St32(base, out + 12, 0xFFFFFFFFu);
  St32(base, out + 16, 0xFFFFFFFFu);
  St32(base, out + 20, last ? 1u : 0u);
  ctx.r3.u64 = 0;
}

// tw2de (2026-12-20, the black screen): the player's per-frame decode tick.
//
// 0x828B3E48 is a real function entry, and the movie player's manager (0x828AC4E8) calls it every frame. It dispatches
// on its object's status word at +4 and returns at once for status 0, 6, 7 and 9, so that word says whether the player
// ever asks its decoder for a picture - which is the one thing no log we hold has shown. Four lines, then every 600th.

extern "C" void TW2_PortLog(const char *msg);
extern "C" uint64_t TW2_UsmPictureSeq();
extern "C" uint64_t TW2_UsmPicturePeak();  // work953: monotonic decoded count for the finish watch
extern "C" void TW2_UsmCensus(uint64_t *sfv_chunks, uint64_t *chunk_reads, uint64_t *rejected,
                              int64_t *picture_age_ms, int64_t *sfv_age_ms);
extern "C" void TW2_UsmFeedResetForPlayer(uint32_t object);  // work837: used by EvaluateFinishWatch

// tw2de (2026-12-25, 572 loading stall): the movie-finish watch, shared by
// the player's tick and a vblank-driven watchdog.
//
// The manager's removal test reports the movie inactive only when the CRI
// player's status at [object+8]+4 reads 7 (table at 0x828B8B84 maps 1..6
// to 1..5 and 7 to 6); the player leaves status 5 only once that removal
// happens. In 572 the CRI object was null and the work object at +0xbb8
// read status 0 in every tick line, so stage 1 wrote nothing; the old
// code then waited a fixed 10 s to escalate, required 1500 stalled ticks
// + 25 s for a zero-picture player (intro: user skipped at ~63 s first),
// and ran only inside the tick -- which stopped entirely during loading
// (last tick call 1200 at t~125 s, none in the next 456 s), so
// prolog_loop could never be finished and New Game loading gated on it
// forever. Decision logic is pure and harness-proven (F34,
// src/tw2_audio_clock.h): wall-clock, 8 s without a picture and without
// '@SFV' flow (or after producing pictures then stopping), stage-1-noop
// escalates at the next evaluation. A movie still producing pictures
// (menu loop) is never touched. The watchdog is called from the vblank
// pump (device.cpp), throttled to 1 Hz here, so a dead tick cannot veto
// it; it only acts on watches the tick registered, while status is 5.
namespace {
struct FinishWatch {
  uint32_t object = 0;
  uint32_t cri = 0;
  uint32_t bb8 = 0;
  uint8_t *base = nullptr;
  uint64_t entry_pictures = 0;
  uint64_t last_pictures = 0;
  int written_stage = 0;
  bool stage1_wrote = false;
  uint64_t stage1_pictures = 0;  // 590: picture seq when stage 1 fired
  std::chrono::steady_clock::time_point entry_time{};
  std::chrono::steady_clock::time_point last_progress{};
  std::chrono::steady_clock::time_point stage_time{};
  // 589: when the player left status 5. The window is kept across it, so a player that flickers between states
  // cannot restart the 8 s DecideStall needs on every flicker.
  std::chrono::steady_clock::time_point left_time{};
};
FinishWatch g_finish_watches[8];
std::mutex g_finish_watches_mutex;
std::atomic<uint64_t> g_finish_said{0};

int64_t MsSince(std::chrono::steady_clock::time_point now,
                std::chrono::steady_clock::time_point then) {
  return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - then).count());
}

// Caller holds g_finish_watches_mutex. `source` is "tick" or "watchdog".
void EvaluateFinishWatch(FinishWatch &watch, const char *source,
                         std::chrono::steady_clock::time_point now) {
  uint8_t *base = watch.base;
  const uint32_t object = watch.object;
  if (base == nullptr || object == 0 || Ld32(base, object + 4) != 5)
    return;
  const uint64_t pictures = TW2_UsmPicturePeak();
  // work837: entry_time/last_progress are only stamped by the tick when it
  // observes status 5. A watch registered by a tick at another status,
  // whose player then enters 5 while the tick is stopped (the loading
  // shape this watchdog exists for), reached here with both at epoch:
  // entry_age/no_progress read as ~forever and since_entry as every
  // picture ever decoded, so DecideStall force-finished the movie at the
  // first watchdog sample. The non-five branch and the census already
  // guard the epoch case; initialise the window here instead, exactly as
  // the tick does on first observing status 5.
  if (watch.entry_time.time_since_epoch().count() == 0) {
    watch.entry_pictures = pictures;
    watch.last_pictures = pictures;
    watch.entry_time = now;
    watch.last_progress = now;
    TW2_UsmFeedResetForPlayer(object);
    return;
  }
  // work918: '>' not '!=' (a seq drop to 0 is not progress). work953: the
  // watch now reads TW2_UsmPicturePeak, the monotonic decoded count, not
  // TW2_UsmPictureSeq (0 while no picture is held: feed reset / gap flush
  // cleared have). Seq also poisoned since_entry: entry 250, decoded to
  // 297, have cleared -> since_entry read 0, so DecideStalledNonFive's
  // produced-pictures gate never fired and the status-5 produced-then-
  // stopped bypass was lost while SFV still flowed. Peak keeps entry/
  // progress/stage-1 baselines in one monotonic domain; an entry taken
  // while have is false also no longer inflates since_entry by the whole
  // previous movie on the first new picture.
  if (pictures > watch.last_pictures) {
    watch.last_pictures = pictures;
    watch.last_progress = now;
  }
  uint64_t sfv_chunks = 0, chunk_reads = 0, rejected = 0;
  int64_t picture_age_ms = -1, sfv_age_ms = -1;
  TW2_UsmCensus(&sfv_chunks, &chunk_reads, &rejected, &picture_age_ms, &sfv_age_ms);
  tw2_audio_clock::StallInput in;
  in.since_entry_pictures = pictures >= watch.entry_pictures ? pictures - watch.entry_pictures : 0;
  in.entry_age_ms = MsSince(now, watch.entry_time);
  in.no_progress_ms = MsSince(now, watch.last_progress);
  in.sfv_age_ms = sfv_age_ms;
  in.written_stage = watch.written_stage;
  in.stage1_wrote = watch.stage1_wrote;
  in.stage_age_ms = watch.written_stage == 1 ? MsSince(now, watch.stage_time) : 0;
  in.pictures_since_stage1 =
      pictures >= watch.stage1_pictures ? pictures - watch.stage1_pictures : 0;
  const tw2_audio_clock::StallAction action = tw2_audio_clock::DecideStall(in);
  if (action == tw2_audio_clock::StallAction::kNone)
    return;
  if (action == tw2_audio_clock::StallAction::kCancelStage) {
    // 590: pictures resumed after stage 1; the movie is alive again.
    watch.written_stage = 0;
    watch.stage1_wrote = false;
    watch.stage1_pictures = pictures;
    return;
  }
  const uint32_t cri_object = Ld32(base, object + 8);
  const uint32_t bb8_object = Ld32(base, object + 0xbb8);
  const bool cri_valid = cri_object >= 0x80000000u && cri_object < 0xA0000000u;
  const bool bb8_valid = bb8_object >= 0x80000000u && bb8_object < 0xA0000000u;
  const uint64_t m = g_finish_said.fetch_add(1, std::memory_order_relaxed) + 1;
  if (action == tw2_audio_clock::StallAction::kFinishCri) {
    const uint32_t cri_status = cri_valid ? Ld32(base, cri_object + 4) : 0u;
    const uint32_t bb8_status = bb8_valid ? Ld32(base, bb8_object + 4) : 0u;
    bool wrote_cri = false, wrote_bb8 = false;
    if (cri_valid && cri_status != 7) {
      St32(base, cri_object + 4, 7);
      wrote_cri = true;
    }
    if (bb8_valid && bb8_status >= 1 && bb8_status <= 6) {
      St32(base, bb8_object + 4, 7);
      wrote_bb8 = true;
    }
    watch.written_stage = 1;
    watch.stage1_wrote = wrote_cri || wrote_bb8;
    watch.stage1_pictures = pictures;
    watch.stage_time = now;
    if (m <= 6 || m % 600 == 0) {
      char line[400];
      std::snprintf(line, sizeof(line),
                    "movie finish: player %08X status 5 via %s (picture %llu, %llu since entry, no progress "
                    "%lld ms, sfv chunks %llu reads %llu rejected %llu, picture age %lld ms, sfv age %lld ms, "
                    "cri %08X status %u wrote %d, bb8 %08X status %u wrote %d, %llu write(s))",
                    object, source, static_cast<unsigned long long>(pictures),
                    static_cast<unsigned long long>(in.since_entry_pictures),
                    static_cast<long long>(in.no_progress_ms),
                    static_cast<unsigned long long>(sfv_chunks),
                    static_cast<unsigned long long>(chunk_reads),
                    static_cast<unsigned long long>(rejected),
                    static_cast<long long>(picture_age_ms), static_cast<long long>(sfv_age_ms), cri_object,
                    cri_status, wrote_cri ? 1 : 0, bb8_object, bb8_status, wrote_bb8 ? 1 : 0,
                    static_cast<unsigned long long>(m));
      TW2_PortLog(line);
    }
  } else {  // kFinishPlayer
    St32(base, object + 4, 7);
    watch.written_stage = 2;
    watch.stage_time = now;
    if (m <= 6 || m % 600 == 0) {
      char line[320];
      std::snprintf(line, sizeof(line),
                    "movie finish: player %08X still status 5 via %s, player status now 7 "
                    "(stage1 wrote %d, picture %llu, %llu since entry, no progress %lld ms, %llu write(s))",
                    object, source, watch.stage1_wrote ? 1 : 0,
                    static_cast<unsigned long long>(pictures),
                    static_cast<unsigned long long>(in.since_entry_pictures),
                    static_cast<long long>(in.no_progress_ms), static_cast<unsigned long long>(m));
      TW2_PortLog(line);
    }
  }
}
}  // namespace

extern "C" bool TW2_FlagFilePresent(const char *name);
extern "C" uint64_t TW2_UsmPictureSeq();
extern "C" uint64_t TW2_UsmPicturePeak();  // work953: monotonic decoded count for the finish watch
extern "C" void TW2_UsmCensus(uint64_t *sfv_chunks, uint64_t *chunk_reads,
                              uint64_t *rejected, int64_t *picture_age_ms,
                              int64_t *sfv_age_ms);
// work1012d: SFA side of the same feed, for the movie-watch census.
// 698 Audio On froze at status 255 with sfa-bytes ~67x healthy rate
// (work996); the watch census named pictures/SFV only, so one log
// could not split "ADX still spinning at the freeze" from "demux
// stopped with the picture". Log-only.
extern "C" void TW2_UsmSfaCensus(uint64_t *sfa_chunks, uint64_t *sfa_bytes,
                                 int64_t *sfa_age_ms);

// Called from the vblank pump thread (device.cpp, weak symbol): the tick
// stops during loading, presents/vblanks do not. 1 Hz is plenty for an
// 8 s stall decision and keeps the census lock off the vblank path.
extern "C" bool TW2_FlagFilePresent(const char *name);

// work736 census (log-only, escape tw2-audio-no-black-census.txt): the
// finish watch is silent whenever the player is NOT in status 5, and
// DecideStall is silent while pictures flow - so a post-intro black
// screen in any other status (or with black pictures still decoding)
// leaves no movie line at all. Name every registered watch every 10 s
// whatever its status: player/CRI/bb8 status + picture/SFV ages split
// "movie never finished" from "movie finished, guest/menu black".
static void LogMovieWatchCensus(FinishWatch &watch,
                         std::chrono::steady_clock::time_point now) {
  static const bool no_census =
      TW2_FlagFilePresent("tw2-audio-no-black-census.txt");
  if (no_census || watch.base == nullptr || watch.object == 0)
    return;
  uint8_t *base = watch.base;
  const uint32_t object = watch.object;
  const uint32_t cri_object = Ld32(base, object + 8);
  const uint32_t bb8_object = Ld32(base, object + 0xbb8);
  const bool cri_valid = cri_object >= 0x80000000u && cri_object < 0xA0000000u;
  const bool bb8_valid = bb8_object >= 0x80000000u && bb8_object < 0xA0000000u;
  uint64_t sfv_chunks = 0, chunk_reads = 0, rejected = 0;
  int64_t picture_age_ms = -1, sfv_age_ms = -1;
  TW2_UsmCensus(&sfv_chunks, &chunk_reads, &rejected, &picture_age_ms,
                &sfv_age_ms);
  uint64_t sfa_chunks = 0, sfa_bytes = 0;
  int64_t sfa_age_ms = -1;
  TW2_UsmSfaCensus(&sfa_chunks, &sfa_bytes, &sfa_age_ms);
  char line[560];
  std::snprintf(
      line, sizeof(line),
      "movie watch census: player %08X status %u cri %08X status %u bb8 "
      "%08X status %u pictures %llu entry-age-ms %lld no-progress-ms %lld "
      "picture-age-ms %lld sfv-age-ms %lld sfv-chunks %llu written-stage "
      "%d sfa-chunks %llu sfa-bytes %llu sfa-age-ms %lld "
      "(escape tw2-audio-no-black-census.txt)",
      object, Ld32(base, object + 4), cri_object,
      cri_valid ? Ld32(base, cri_object + 4) : 0u, bb8_object,
      bb8_valid ? Ld32(base, bb8_object + 4) : 0u,
      static_cast<unsigned long long>(TW2_UsmPictureSeq()),
      static_cast<long long>(
          watch.entry_time.time_since_epoch().count() == 0
              ? -1
              : MsSince(now, watch.entry_time)),
      static_cast<long long>(
          watch.last_progress.time_since_epoch().count() == 0
              ? -1
              : MsSince(now, watch.last_progress)),
      static_cast<long long>(picture_age_ms),
      static_cast<long long>(sfv_age_ms),
      static_cast<unsigned long long>(sfv_chunks), watch.written_stage,
      static_cast<unsigned long long>(sfa_chunks),
      static_cast<unsigned long long>(sfa_bytes),
      static_cast<long long>(sfa_age_ms));
  TW2_PortLog(line);
}

extern "C" void Tw2MovieStallWatchdog() {
  static std::atomic<int64_t> last_ms{0};
  const int64_t now_ms = int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
  int64_t prev = last_ms.load(std::memory_order_relaxed);
  if (now_ms - prev < 1000 ||
      !last_ms.compare_exchange_strong(prev, now_ms, std::memory_order_relaxed))
    return;
  const auto now = std::chrono::steady_clock::now();
  // work736: census cadence counter (watchdog runs at 1 Hz).
  static std::atomic<uint64_t> census_ticks{0};
  const bool census_due = census_ticks.fetch_add(1) % 10 == 9;
  std::lock_guard lock(g_finish_watches_mutex);
  for (auto &watch : g_finish_watches) {
    if (watch.object == 0 || watch.base == nullptr)
      continue;
    const uint32_t status = Ld32(watch.base, watch.object + 4);
    // work1012d: a stalled watch (698: status 255, no-progress
    // 8038 ms, outside every finish gate) was named only every
    // 10 s, so the freeze shape got ~2 lines and no SFA rate.
    // Name it at the watchdog's 1 Hz while stalled; healthy
    // watches keep the 10 s cadence. Log-only, no force-finish
    // widening: 255 semantics are still unknown (work996).
    const bool stalled =
        watch.last_progress.time_since_epoch().count() != 0 &&
        MsSince(now, watch.last_progress) >= 8000;
    if (census_due || stalled)
      LogMovieWatchCensus(watch, now);
    if (status != 5) {
      // 590 (W2): stamp left_time like the tick instead of clearing, so a
      // 1 Hz sample out of status 5 cannot restart the 589 window; clear
      // only after 30 s out (a different movie).
      if (watch.left_time.time_since_epoch().count() == 0)
        watch.left_time = now;
      else if (MsSince(now, watch.left_time) >= 30000 &&
               (watch.written_stage != 1 || status >= 7)) {
        // work918: stage 1 + status >= 7 is stage 1 SUCCEEDING (player
        // done); work790's hold only applies while stage 2 may still be
        // needed (status 1..6). Before, such a watch was never cleared
        // by tick or watchdog and leaked its slot for the whole run.
        // work790: never clear while stage 2 is pending - a stage 1
        // that fired after 25 s out of status 5 (pictures flowed for
        // most of the window, then stopped) was wiped at 30 s before
        // its 5 s grace elapsed, so the player was never finished and
        // the watch never re-armed. Stage 2 or the picture-resume
        // cancel resolves stage 1 first; then the clear proceeds.
        watch = FinishWatch{};
        continue;
      }
      // work746: the status==5 gate blind spot. A player that played
      // (entered 5, produced pictures), left 5 for a non-done status,
      // and then produced no picture and received no '@SFV' for the
      // full stall window is never finished by the watch above - the
      // "intro plays, then black" shape. DecideStalledNonFive only
      // fires for that proven shape and reuses the two-stage finish.
      // Escape tw2-movie-no-finish-nonfive.txt restores status==5-only.
      static const bool no_finish_nonfive =
          TW2_FlagFilePresent("tw2-movie-no-finish-nonfive.txt");
      if (watch.entry_time.time_since_epoch().count() != 0 &&
          watch.written_stage < 2) {
        const uint64_t pictures = TW2_UsmPicturePeak();
        if (pictures > watch.last_pictures) {  // work918/953: peak, see EvaluateFinishWatch
          watch.last_pictures = pictures;
          watch.last_progress = now;
        }
        uint64_t sfv_chunks = 0, chunk_reads = 0, rejected = 0;
        int64_t picture_age_ms = -1, sfv_age_ms = -1;
        TW2_UsmCensus(&sfv_chunks, &chunk_reads, &rejected,
                      &picture_age_ms, &sfv_age_ms);
        const tw2_audio_clock::StallAction action =
            tw2_audio_clock::DecideStalledNonFive(
                status,
                pictures >= watch.entry_pictures
                    ? pictures - watch.entry_pictures
                    : 0,
                MsSince(now, watch.last_progress), sfv_age_ms,
                MsSince(now, watch.left_time), watch.written_stage,
                watch.stage1_wrote,
                watch.written_stage == 1
                    ? MsSince(now, watch.stage_time)
                    : 0,
                pictures >= watch.stage1_pictures
                    ? pictures - watch.stage1_pictures
                    : 0,
                no_finish_nonfive);
        if (action == tw2_audio_clock::StallAction::kCancelStage) {
          // work790: pictures resumed after stage 1; the movie is
          // alive again (mirror EvaluateFinishWatch's cancel).
          watch.written_stage = 0;
          watch.stage1_wrote = false;
          watch.stage1_pictures = pictures;
        } else if (action == tw2_audio_clock::StallAction::kFinishCri) {
          const uint32_t cri_object = Ld32(watch.base, watch.object + 8);
          const uint32_t bb8_object =
              Ld32(watch.base, watch.object + 0xbb8);
          const bool cri_valid =
              cri_object >= 0x80000000u && cri_object < 0xA0000000u;
          const bool bb8_valid =
              bb8_object >= 0x80000000u && bb8_object < 0xA0000000u;
          bool wrote = false;
          if (cri_valid && Ld32(watch.base, cri_object + 4) != 7) {
            St32(watch.base, cri_object + 4, 7);
            wrote = true;
          }
          if (bb8_valid) {
            const uint32_t bb8_status = Ld32(watch.base, bb8_object + 4);
            if (bb8_status >= 1 && bb8_status <= 6) {
              St32(watch.base, bb8_object + 4, 7);
              wrote = true;
            }
          }
          watch.written_stage = 1;
          watch.stage1_wrote = wrote;
          watch.stage1_pictures = pictures;
          watch.stage_time = now;
          char line[320];
          std::snprintf(
              line, sizeof(line),
              "movie finish nonfive: player %08X status %u via watchdog "
              "(picture %llu, no progress %lld ms, sfv age %lld ms, "
              "left status 5 %lld ms, cri/bb8 -> 7 wrote %d; escape "
              "tw2-movie-no-finish-nonfive.txt)",
              watch.object, status,
              static_cast<unsigned long long>(pictures),
              static_cast<long long>(MsSince(now, watch.last_progress)),
              static_cast<long long>(sfv_age_ms),
              static_cast<long long>(MsSince(now, watch.left_time)),
              wrote ? 1 : 0);
          TW2_PortLog(line);
        } else if (action ==
                   tw2_audio_clock::StallAction::kFinishPlayer) {
          St32(watch.base, watch.object + 4, 7);
          watch.written_stage = 2;
          watch.stage_time = now;
          char line[256];
          std::snprintf(
              line, sizeof(line),
              "movie finish nonfive: player %08X still status %u via "
              "watchdog, player status now 7 (stage1 wrote %d, no "
              "progress %lld ms)",
              watch.object, status, watch.stage1_wrote ? 1 : 0,
              static_cast<long long>(MsSince(now, watch.last_progress)));
          TW2_PortLog(line);
        }
      }
      continue;
    }
    // work837: mirror the tick's generation reset before clearing
    // left_time. The tick resets a written stage on re-entry to status 5
    // only while left_time still proves the player was out of 5; this
    // watchdog cleared left_time unconditionally, so a 1 Hz sample landing
    // in status 5 before the next tick (tick stopped during loading, then
    // a new movie on the reused player) destroyed that proof: an inherited
    // stage 2 made DecideStall return kNone for the new movie forever,
    // and an inherited stage 1 could escalate it to kFinishPlayer.
    if (watch.left_time.time_since_epoch().count() != 0 &&
        watch.written_stage > 0) {
      const uint64_t pictures = TW2_UsmPicturePeak();
      watch.written_stage = 0;
      watch.stage1_wrote = false;
      watch.stage1_pictures = pictures;
      watch.entry_pictures = pictures;
      watch.last_pictures = pictures;
      watch.entry_time = now;
      watch.last_progress = now;
      TW2_UsmFeedResetForPlayer(watch.object);
    }
    watch.left_time = {};
    EvaluateFinishWatch(watch, "watchdog", now);
  }
}

REX_EXTERN(__imp__sub_828B3E48);
extern "C" void TW2_PortLog(const char *msg);
// tw2de (2026-12-21): how many pictures the decoder has produced (defined below, with the hand-off).
extern "C" uint64_t TW2_UsmPictureSeq();
extern "C" uint64_t TW2_UsmPicturePeak();  // work953: monotonic decoded count for the finish watch
// tw2de (2026-12-23, intro stall): per-player feed reset + hand-off census (defined with the hand-off below).
extern "C" void TW2_UsmFeedResetForPlayer(uint32_t object);
extern "C" void TW2_UsmCensus(uint64_t *sfv_chunks, uint64_t *chunk_reads, uint64_t *rejected,
                              int64_t *picture_age_ms, int64_t *sfv_age_ms);
extern "C" REX_FUNC(sub_828B3E48) {
  static std::atomic<uint64_t> calls{0};
  const uint64_t n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t object = ctx.r3.u32;
  if (n <= 4 || n % 600 == 0) {
    char line[320];
    // tw2de (2026-12-21): the movie-completion question in one line. status is the state machine's word; +0xb64 is the
    // stream the pump reads, +0xc5c is CRI's decoder error flag and +0x5c0 the channel the pump is on. +0xbbc and
    // +0xbc0 are printed raw, not as a chunk count: the hand-off's own "usm chunk" counter ran to the hundreds in a run
    // where this word read zero, so it is not the count and a named field that reads zero is worse than a raw one.
    //
    // +0x37c is the callback object the player asks whether it is finished (vtable 0x820EE73C, its finished virtual
    // 0x828A2818 asks 0x828A4958 whether the player is still in the movie manager's list at cb+0xc, count at cb+0x10),
    // and +0x350 is the frame counter it compares against the threshold at +0xec. The player leaves status 5 only once
    // that list no longer holds it, so these three say whether the removal ever happens.
    const uint32_t callback = Ld32(base, object + 0x37c);
    const bool callback_ok = callback >= 0x80000000u && callback < 0xA0000000u;
    // tw2de (2026-12-21): the CRI player's own status at [object+8]+4 is the word that decides it. The manager's
    // removal test (0x828A9638 -> 0x828A8B18) reports the movie inactive only when that word is 7: the table at
    // 0x828B8B84 maps 1..6 to 1..5 and 7 to 6, and 6 is what removes the entry. So the CRI player has to reach 7 for
    // the game player to leave status 5, and this field says whether it ever does.
    const uint32_t cri = Ld32(base, object + 8);
    const bool cri_ok = cri >= 0x80000000u && cri < 0xA0000000u;
    std::snprintf(line, sizeof(line),
                  "movie tick: call %llu object %08X status %u stream %08X bbc %08X error %u channel %u words %08X %08X "
                  "cb %08X listed %u frame %u of %u cri %08X status %u bb8 %08X bb8status %u",
                  static_cast<unsigned long long>(n), object, Ld32(base, object + 4), Ld32(base, object + 0xb64),
                  Ld32(base, object + 0xbbc), Ld32(base, object + 0xc5c), Ld16(base, object + 0x5c0),
                  Ld32(base, object + 0xbb8), Ld32(base, object + 0xbc0), callback,
                  callback_ok ? Ld32(base, callback + 0x10) : 0u, Ld32(base, object + 0x350),
                  Ld32(base, object + 0xec), cri, cri_ok ? Ld32(base, cri + 4) : 0u, Ld32(base, object + 0xbb8),
                  (Ld32(base, object + 0xbb8) >= 0x80000000u && Ld32(base, object + 0xbb8) < 0xA0000000u)
                      ? Ld32(base, Ld32(base, object + 0xbb8) + 4)
                      : 0u);
    TW2_PortLog(line);
  }
  // Register/refresh this player's finish watch, then evaluate it.
  // The watchdog (above) re-evaluates the same watch from the vblank
  // pump if this tick stops being called, as it did in 572 loading.
  {
    const uint32_t state = Ld32(base, object + 4);
    const uint32_t cri_object = Ld32(base, object + 8);
    const uint32_t bb8_object = Ld32(base, object + 0xbb8);
    const bool cri_valid = cri_object >= 0x80000000u && cri_object < 0xA0000000u;
    const bool bb8_valid = bb8_object >= 0x80000000u && bb8_object < 0xA0000000u;
    const uint64_t pictures = TW2_UsmPicturePeak();
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(g_finish_watches_mutex);
    FinishWatch *watch = nullptr;
    for (auto &w : g_finish_watches)
      if (w.object == object)
        watch = &w;
    if (!watch) {
      for (auto &w : g_finish_watches)
        if (!w.object) {
          watch = &w;
          break;
        }
      if (!watch)
        watch = &g_finish_watches[0];  // full: evict the first (players are few)
      *watch = FinishWatch{};
      watch->object = object;
    }
    // 589: the window belongs to the PLAYER, not to the sub-objects it happens to point at this tick. Until now any
    // change of the CRI address ([player+8]) or of the work object ([player+0xbb8]) reset entry_time and
    // last_progress, and so did a single tick out of status 5 - so a player that re-points, or that flickers between
    // states, can never accumulate the 8 s DecideStall asks for. The movie is then never finished, never leaves the
    // manager's list, and prolog_loop's loading gate - which is exactly that removal - stays shut while the loading
    // screen keeps animating.
    if (cri_valid && watch->cri != cri_object && watch->cri != 0 &&
        watch->written_stage > 0) {
      // 590 (W1): a new CRI object after a stage was written is a new
      // generation; inheriting stage 2 would make DecideStall return
      // kNone forever, inheriting stage 1 would force-finish it.
      watch->written_stage = 0;
      watch->stage1_wrote = false;
      watch->stage1_pictures = pictures;
      watch->entry_pictures = pictures;
      watch->last_pictures = pictures;
      watch->entry_time = now;
      watch->last_progress = now;
      TW2_UsmFeedResetForPlayer(object);
    }
    if (cri_valid && watch->cri != cri_object) {
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
        char line[240];
        std::snprintf(line, sizeof(line),
                      "movie watch: player %08X cri %08X -> %08X at status %u, window kept (picture %llu, %lld ms in)",
                      object, watch->cri, cri_object, state, static_cast<unsigned long long>(pictures),
                      static_cast<long long>(MsSince(now, watch->entry_time)));
        TW2_PortLog(line);
      }
      watch->cri = cri_object;
    }
    if (bb8_valid && watch->bb8 != bb8_object)
      watch->bb8 = bb8_object;
    // work918: base was stored only in the status-5 branch below, but the
    // watchdog (and census) skip watches with base == nullptr. A player
    // first ticked outside status 5 whose tick then stopped -- the exact
    // loading shape the watchdog exists for -- was therefore invisible to
    // it when it entered status 5, and work837's epoch-window init in
    // EvaluateFinishWatch was unreachable for that shape. The guest base
    // is the same flat mapping at every status; store it on registration.
    watch->base = base;
    if (state == 5) {
      if (watch->left_time.time_since_epoch().count() != 0 &&
          watch->written_stage > 0) {
        // 590 (W1): re-entry after an observed out-of-status-5 with a
        // stage already written is a different movie on a reused player;
        // reset the generation instead of poisoning/force-finishing it.
        // No stage written: keep the 589 flicker window as designed.
        watch->written_stage = 0;
        watch->stage1_wrote = false;
        watch->stage1_pictures = pictures;
        watch->entry_pictures = pictures;
        watch->last_pictures = pictures;
        watch->entry_time = now;
        watch->last_progress = now;
        TW2_UsmFeedResetForPlayer(object);
      }
      if (watch->entry_time.time_since_epoch().count() == 0) {
        watch->entry_pictures = pictures;
        watch->last_pictures = pictures;
        watch->entry_time = now;
        watch->last_progress = now;
        TW2_UsmFeedResetForPlayer(object);
      }
      watch->left_time = {};
      EvaluateFinishWatch(*watch, "tick", now);
    } else if (watch->entry_time.time_since_epoch().count() != 0) {
      // Out of status 5: keep the watch, so a re-entry within 30 s continues the same window. A player that has been
      // out of it that long is a different movie and starts over.
      if (watch->left_time.time_since_epoch().count() == 0)
        watch->left_time = now;
      else if (MsSince(now, watch->left_time) >= 30000 &&
               (watch->written_stage != 1 || state >= 7))
        *watch = FinishWatch{};  // work790/918: stage 2 pending only at status 1..6, see watchdog
    }
  }
  __imp__sub_828B3E48(ctx, base);
}

// tw2de (2026-12-20, the black screen): where the decoded picture goes.
//
// 0x828B2E68 is a real function entry and the player's play branch calls it every frame (status 5 in the 17:05 run).
// It is handed the player and the object the player took at +0xbb8. The player's +8 holds the sub-object whose +0xc5c
// is CRI's error flag, and the decoder the probes named (0x43E5B600) is that object's. Printing its three plane
// pointers beside the address the movie quad samples (0D24C000) says whether the picture is written somewhere else -
// a missing conversion - or nowhere at all - the decoder itself.
REX_EXTERN(__imp__sub_828B2E68);
// tw2de (2026-12-20, the proving test): the player's play-branch call, every frame.
//
// Three things in one hook, because the run has to answer them together:
//  - which object holds the decoder context (the planes at +5008, the pitches at +5020), printed for both candidates:
//    the CRI player at [player+8] and the work object that appeared at [player+0xbb8] when play began;
//  - whether those look sane (three guest pointers, a luma pitch of at least the movie's 1280);
//  - a full YUV420 pattern written into them once a second - luma 16..235 with a bar that moves, chroma 128 - so a
//    picture on screen proves the decoder's output reaches the texture and the scan-out, and a stale buffer cannot be
//    mistaken for a live one. Everything is reversible: delete the block, nothing else reads it.
namespace {
// CRI's own rules for a frame descriptor - 0x828B9750 checks exactly these before it uses one: three non-null,
// 32-byte-aligned, distinct plane pointers and two strides in 1..0x4000 that are 32-aligned as well. The 9252d22 run
// let 4035E003 / 71408500 / 7420434B with strides 25568/1307 through a looser gate and painted nothing, so the gate is
// now CRI's own.
bool SaneDescriptor(uint32_t u, uint32_t v, uint32_t y, uint32_t pitch_c, uint32_t pitch_y) {
  if (u < 0x10000000u || v < 0x10000000u || y < 0x10000000u)
    return false;
  if (((u | v | y) & 0x1Fu) != 0)
    return false;
  if (u == v || u == y || v == y)
    return false;
  if (pitch_c < 1 || pitch_c > 0x4000 || pitch_y < 1 || pitch_y > 0x4000)
    return false;
  return ((pitch_c | pitch_y) & 0x1Fu) == 0;
}

// 589: how many rows of a plane fit before the next plane the descriptor names above it. The descriptor carries no
// height, so this is the only bound the port has, and it is the one that stops a 720-line picture from running past a
// 672-line guest surface: 1280x672 is the game's own scene size (renut_engine/cpu/tw2de_scene_size.cpp), the movies
// decode at 1280x720, and the copy below wrote all 720 rows at the guest's pitch - 48 rows of guest memory the game
// owns, past the end of its movie surface. On a contiguous layout the bound is exactly the surface height; with no
// plane above it, the caller's row count is left alone.
int RowsToNextPlane(uint32_t plane, uint32_t pitch, uint32_t a, uint32_t b, int rows) {
  if (pitch == 0)
    return rows;
  uint32_t next = 0;
  if (a > plane)
    next = a;
  if (b > plane && (next == 0 || b < next))
    next = b;
  if (next == 0)
    return rows;
  const uint32_t fits = (next - plane) / pitch;
  if (fits == 0)
    return rows;
  return int(fits) < rows ? int(fits) : rows;
}
std::atomic<unsigned> g_clamp_said{0};
int ClampRows(const char *what, uint32_t plane, uint32_t pitch, uint32_t a, uint32_t b, int rows) {
  const int fits = RowsToNextPlane(plane, pitch, a, b, rows);
  if (fits < rows && g_clamp_said.fetch_add(1, std::memory_order_relaxed) < 8) {
    char line[240];
    std::snprintf(line, sizeof(line),
                  "usm copy: %s plane %08X pitch %u holds %d of %d rows; the rest of the picture is not written (the "
                  "guest surface is shorter than the decoded frame)",
                  what, plane, pitch, fits, rows);
    TW2_PortLog(line);
  }
  return fits;
}

}  // namespace

// tw2de (2026-12-20, 17:55): the hand-off at real entries.
//
// The four addresses the decoder used to hang off (0x828C1FA0, 0x828C2290, 0x828BB068, 0x828BA288) are mid-instruction
// in this image - 0x828C2290 lands in a constant-table initialiser - so nothing ever entered the decoder and not one
// [usm] line has appeared in any log. The movie's data path here has two real function entries:
//   0x828B96B0  reads one chunk of the USM stream: a 16-byte header (word0 the chunk id, word1 the chunk's size) and
//               returns the payload and its length (r3, *r5). '@SFV' chunks carry the MPEG-1 video.
//   0x828B9750  submits a frame: its descriptor's planes at +0x20/+0x24/+0x28 and strides at +0x2c/+0x2e, which CRI
//               checks itself before use.
// FFmpeg is fed the video chunks as the guest reads them off its own stream - not a second decode of the file - and the
// newest picture it produces goes into the planes of the frame being submitted.
//
// Off for a run without a build: a file named tw2-usm-off.txt beside default.xex or in /storage/emulated/0/Download.
// That leaves the guest's own Sofdec decode exactly as it was. tw2de_usm_ffmpeg 0 does the same at init.
extern "C" bool TW2_FlagFilePresent(const char *name);

namespace {
constexpr const char *kUsmOffFlag = "tw2-usm-off.txt";
constexpr uint32_t kChunkSfv = 0x40534656u;  // '@SFV', the video chunks of a CRI USM stream

struct StreamFeed {
  std::mutex mutex;
  Movie movie;
  std::vector<uint8_t> plane[3];  // Y, Cb, Cr of the newest picture
  int w = 0, h = 0;
  uint64_t chunks = 0, fed_bytes = 0, pictures = 0, taken = 0, rejected = 0, filled = 0;
  // work837: the destination each one-shot gate last wrote. The gates keyed
  // on the picture count alone, so the same picture submitted to a different
  // descriptor (alternating plane sets) or bound to a different surface was
  // skipped and that destination kept its stale/black contents until the
  // next picture -- forever, for a paused/last frame.
  uint32_t taken_u = 0, taken_v = 0, taken_y = 0, taken_pitch_c = 0, taken_pitch_y = 0;
  uint32_t filled_va = 0, filled_pitch = 0, filled_height = 0, filled_endian = 0;
  bool filled_tiled = false;
  // tw2de (2026-12-23, intro stall): the census the log never had (BI3/BI9) - chunk ids seen, why
  // chunks were rejected, and when the last picture / '@SFV' chunk actually arrived.
  uint64_t chunk_reads = 0, sfv_chunks = 0, sfa_chunks = 0, other_chunks = 0;
  // work752 ADX census: '@SFA' payload bytes + last arrival, so an Audio-On
  // log splits CRI ADX starvation (sfa-age grows) from a dead ADX voice /
  // mixer (sfa advancing, window-ch-peak 0) from the AAudio route (peak > 0).
  uint64_t sfa_bytes = 0;
  // work1002 (work996): sfa_bytes alone was misread as ADX flow;
  // its 698 magnitude (~67x the 54 KB/s stereo-48k ADX rate) says
  // over-read, capacity-len, or misclassification. Shape counters
  // split those: empty reads, largest single len (capacity shape),
  // and same payload+len as the previous '@SFA' (re-read shape;
  // weak alone - buffer reuse inflates it - see Audio996UsmCensus).
  uint64_t sfa_empty = 0, sfa_len_max = 0, sfa_repeats = 0;
  uint32_t last_sfa_payload = 0, last_sfa_len = 0;
  // work1017b payload-header census (see Audio996UsmCensus).
  uint64_t sfa_hdr_ok = 0, sfa_hdr_bad = 0;
  uint64_t sfa_type_stream = 0, sfa_type_header = 0;
  uint64_t sfa_type_end = 0, sfa_type_seek = 0;
  uint64_t sfa_padding_bytes = 0;
  int64_t sfa_frame_time_last = -1, sfa_frame_time_max = -1;
  int64_t sfa_frame_rate_last = -1;
  int64_t first_sfa_ms = 0;
  int64_t adx_magic = -1, adx_encoding = -1, adx_block_size = -1;
  int64_t adx_channels = -1, adx_sample_rate = -1;
  int64_t adx_total_samples = -1, adx_version_flags = -1;
  bool adx_header_seen = false;  // work1019b: codec header latched
  // work1024c: attempts per track (index = CRI track 00-31),
  // reset with the epoch; a global budget let early tracks
  // starve the selected track's header parse (see clock header).
  int adx_header_attempts[32] = {};
  uint64_t sfa_epoch = 0, sfa_crid_chunks = 0;  // work1024c
  // work1023c per-track split (see Audio996UsmCensus).
  uint64_t sfa_stream_bytes = 0, sfa_primary_stream_bytes = 0;
  int64_t sfa_primary_channel = -1;
  int64_t sfa_primary_frame_time_last = -1;
  uint32_t sfa_channel_mask = 0;
  int64_t adx_channel = -1, adx_magic_channel = -1;
  // work1025c HCA shape (see DecideHcaHeader in the clock header).
  int64_t hca_version = -1, hca_channels = -1, hca_sample_rate = -1;
  int64_t hca_block_size = -1, hca_block_count = -1;
  // work1026c: validated-shape track (see clock header).
  bool adx_shape_seen = false;
  int64_t codec_shape_channel = -1;
  // work1027c variant '@SFA' ids (see Audio996UsmCensus).
  uint64_t sfa_variant_chunks = 0, sfa_variant_bytes = 0;
  uint32_t sfa_variant_mask = 0;
  uint64_t sfa_crid_empty = 0;  // work1028c empty-'CRID' polls
  uint64_t rejected_cap = 0, rejected_nostart = 0, rejected_send = 0;
  bool have = false;
  std::chrono::steady_clock::time_point last{};
  std::chrono::steady_clock::time_point last_sfv{};
  std::chrono::steady_clock::time_point last_sfa{};
  std::chrono::steady_clock::time_point last_picture{};
};
StreamFeed g_feed;
uint8_t *g_guest_base = nullptr;  // set by the hooks: the flat mapping the decoder's planes and the texture live in

bool UsmHandoffOn() {
  static const bool off = TW2_FlagFilePresent(kUsmOffFlag);
  return !off && REXCVAR_GET(tw2de_usm_ffmpeg) != 0;
}

void CopyPlane(std::vector<uint8_t> &out, const uint8_t *src, int linesize, int w, int h) {
  out.resize(size_t(w) * size_t(h));
  for (int r = 0; r < h; ++r)
    std::memcpy(out.data() + size_t(r) * w, src + size_t(r) * linesize, w);
}

// One '@SFV' chunk, from its first start code on, so the sub-header CRI puts in front of the picture does not reach
// FFmpeg.
void FeedVideoChunk(uint8_t *base, uint32_t va, uint32_t len) {
  if (va < 0x10000000u || len < 8 || len > (4u << 20)) {
    std::lock_guard lock(g_feed.mutex);
    ++g_feed.rejected;
    ++g_feed.rejected_cap;
    return;
  }
  const uint8_t *p = base + va;
  const uint32_t off = NextStartCode(p, 0, len);
  if (off >= len) {
    std::lock_guard lock(g_feed.mutex);
    ++g_feed.rejected;
    ++g_feed.rejected_nostart;
    return;
  }
  std::lock_guard lock(g_feed.mutex);
  Movie &m = g_feed.movie;
  if (!OpenDecoder(m)) {
    ++g_feed.rejected;
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (g_feed.last.time_since_epoch().count() != 0 && now - g_feed.last > std::chrono::seconds(2)) {
    // a new movie: the pictures before it are no references for this one
    avcodec_flush_buffers(m.avctx);
    g_feed.have = false;
    g_feed.w = g_feed.h = 0;
  }
  g_feed.last = now;
  av_packet_unref(m.packet);
  if (av_new_packet(m.packet, int(len - off)) < 0) {
    ++g_feed.rejected;
    return;
  }
  std::memcpy(m.packet->data, p + off, len - off);
  // work837: AVERROR(EAGAIN) from send_packet means "receive first", not a
  // broken stream; the old code flushed the decoder (dropping every
  // reference picture, so the next P/B pictures decode against a stand-in)
  // and dropped the chunk. Drain, retry the same packet once, and only
  // flush on a real error. The receive loop is a lambda so the drain and
  // the normal path share it.
  auto drain = [&] {
  for (;;) {
    if (avcodec_receive_frame(m.avctx, m.frame) < 0)
      break;
    const int w = m.frame->width, h = m.frame->height;
    if (w > 0 && h > 0 && m.frame->data[0] != nullptr && m.frame->data[1] != nullptr && m.frame->data[2] != nullptr) {
      CopyPlane(g_feed.plane[0], m.frame->data[0], m.frame->linesize[0], w, h);
      CopyPlane(g_feed.plane[1], m.frame->data[1], m.frame->linesize[1], w / 2, h / 2);
      CopyPlane(g_feed.plane[2], m.frame->data[2], m.frame->linesize[2], w / 2, h / 2);
      g_feed.w = w;
      g_feed.h = h;
      g_feed.have = true;
      g_feed.last_picture = std::chrono::steady_clock::now();
      ++g_feed.pictures;
      if (g_feed.pictures <= 4 || g_feed.pictures % 60 == 0) {
        char line[220];
        std::snprintf(line, sizeof(line), "usm hand-off: picture %dx%d (%llu decoded, %llu chunks, %llu bytes fed)", w, h,
                      static_cast<unsigned long long>(g_feed.pictures), static_cast<unsigned long long>(g_feed.chunks),
                      static_cast<unsigned long long>(g_feed.fed_bytes));
        TW2_PortLog(line);
      }
    }
    av_frame_unref(m.frame);
  }
  };
  int send_rc = avcodec_send_packet(m.avctx, m.packet);
  if (send_rc == AVERROR(EAGAIN)) {
    drain();
    send_rc = avcodec_send_packet(m.avctx, m.packet);
  }
  if (send_rc < 0) {
    ++g_feed.rejected;
    ++g_feed.rejected_send;
    avcodec_flush_buffers(m.avctx);
    return;
  }
  g_feed.last_sfv = now;
  ++g_feed.chunks;
  g_feed.fed_bytes += len - off;
  drain();
}

// The newest picture into the frame CRI is submitting. False when there is nothing new to write.
bool WritePictureInto(uint8_t *base, uint32_t desc) {
  std::lock_guard lock(g_feed.mutex);
  if (!g_feed.have)
    return false;
  const uint32_t u = Ld32(base, desc + 0x20), v = Ld32(base, desc + 0x24), y = Ld32(base, desc + 0x28);
  const uint32_t pitch_c = Ld16(base, desc + 0x2c), pitch_y = Ld16(base, desc + 0x2e);
  // work837: same picture, same destination only (see StreamFeed).
  if (g_feed.pictures == g_feed.taken && u == g_feed.taken_u && v == g_feed.taken_v &&
      y == g_feed.taken_y && pitch_c == g_feed.taken_pitch_c && pitch_y == g_feed.taken_pitch_y)
    return false;
  const int w = g_feed.w, h = g_feed.h;
  if (w < 16 || h < 16 || !SaneDescriptor(u, v, y, pitch_c, pitch_y))
    return false;
  if (pitch_y < uint32_t(w) || pitch_c < uint32_t(w / 2))
    return false;
  const int rows_y = ClampRows("luma", y, pitch_y, u, v, h);
  const int rows_u = ClampRows("chroma", u, pitch_c, y, v, h / 2);
  const int rows_v = ClampRows("chroma", v, pitch_c, y, u, h / 2);
  for (int r = 0; r < rows_y; ++r)
    std::memcpy(base + y + size_t(r) * pitch_y, g_feed.plane[0].data() + size_t(r) * w, w);
  for (int r = 0; r < rows_u; ++r)
    std::memcpy(base + u + size_t(r) * pitch_c, g_feed.plane[1].data() + size_t(r) * (w / 2), w / 2);
  for (int r = 0; r < rows_v; ++r)
    std::memcpy(base + v + size_t(r) * pitch_c, g_feed.plane[2].data() + size_t(r) * (w / 2), w / 2);
  rex::memory::MarkStoreCardsAt(base, y, pitch_y * uint32_t(rows_y));
  rex::memory::MarkStoreCardsAt(base, u, pitch_c * uint32_t(rows_u));
  rex::memory::MarkStoreCardsAt(base, v, pitch_c * uint32_t(rows_v));
  g_feed.taken = g_feed.pictures;
  g_feed.taken_u = u;
  g_feed.taken_v = v;
  g_feed.taken_y = y;
  g_feed.taken_pitch_c = pitch_c;
  g_feed.taken_pitch_y = pitch_y;
  static std::atomic<unsigned> said{0};
  if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
    char line[220];
    std::snprintf(line, sizeof(line), "usm hand-off: wrote %dx%d into desc %08X planes %08X %08X %08X strides %u/%u", w, h,
                  desc, u, v, y, pitch_c, pitch_y);
    TW2_PortLog(line);
  }
  return true;
}
}  // namespace

// The surface the renderer samples for the movie is not one of the decoder's planes: it is a 32-bit buffer of its own
// (va 43505540 -> 0D24C000, pitch 1280 texels, four bytes each). Until the guest's own conversion from the planes into
// that surface is found, the picture goes into it directly - luma as grey, alpha opaque - so the decode reaches the
// thing the quad samples. Called from the bind path, once per decoded picture.
// Xenos 2D tiled offset (texture_layout.cpp TiledOffset2D), 32bpp: log2 block bytes = 2.
static uint32_t UsmTiledOffset2D(uint32_t x, uint32_t y, uint32_t pitch_blocks) {
  auto align_mask = [](uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); };
  const uint32_t tiles_per_row = align_mask(pitch_blocks, 32) >> 5;
  const uint32_t shift = 2 + 6;
  const uint32_t tile = (((x >> 5) + (y >> 5) * tiles_per_row) << shift) & 0x1FFFFFFFu;
  const uint32_t micro = (((x & 7) + ((y << 2) & 0x18)) << shift) >> 6;
  const uint32_t a = 2 * (tile + (micro & ~0xFu)) + (micro & 0xF) + (((y >> 3) & 1) << shift) + ((y & 1) << 4);
  const uint32_t b = ((2 * ((x >> 3) + ((y >> 2) & 2))) & 6) + ((y >> 4) & 1);
  return ((b & 1) << 11) + (((a >> 6) & 7) << 8) + ((b & ~1u) << 5) + ((a & ~0x1FFu) << 3) + (a & 0x3F);
}
extern "C" bool TW2_UsmFillSurface(uint32_t va, uint8_t *dst, uint32_t pitch, uint32_t height, bool tiled, uint32_t endian) {
  std::lock_guard lock(g_feed.mutex);
  if (dst == nullptr || !g_feed.have || g_feed.w <= 0 || g_feed.h <= 0)
    return false;
  if (va < 0x1000u || pitch < uint32_t(g_feed.w))
    return false;
  // work837: same picture, same surface only (see StreamFeed).
  if (g_feed.pictures == g_feed.filled && va == g_feed.filled_va && pitch == g_feed.filled_pitch &&
      height == g_feed.filled_height && tiled == g_feed.filled_tiled && endian == g_feed.filled_endian)
    return false;
  const int w = g_feed.w;
  int rows = g_feed.h;
  if (height != 0 && int(height) < rows)
    rows = int(height);
  // dst is the host pointer for the GPU physical surface, computed by the bind path (GuestPhysicalPtr).
  // tw2de (2026-12-21): the picture in colour, the same BT.601 limited-range conversion the present path uses (that
  // path was colour from the start; this one painted luma only, so the movie through the game's own frame came out grey).
  const uint8_t *yp = g_feed.plane[0].data();
  const uint8_t *up = g_feed.plane[1].data();
  const uint8_t *vp = g_feed.plane[2].data();
  const int cw = w / 2, ch = g_feed.h / 2;
  const bool colour = cw > 0 && ch > 0 && up != nullptr && vp != nullptr &&
                      g_feed.plane[1].size() >= size_t(cw) * size_t(ch) &&
                      g_feed.plane[2].size() >= size_t(cw) * size_t(ch);
  for (int r = 0; r < rows; ++r) {
    const uint8_t *src = yp + size_t(r) * size_t(w);
    const uint8_t *urow = colour ? up + size_t(r / 2) * size_t(cw) : nullptr;
    const uint8_t *vrow = colour ? vp + size_t(r / 2) * size_t(cw) : nullptr;
    for (int c = 0; c < w; ++c) {
      const uint8_t luma = src[c];
      uint8_t red = luma, green = luma, blue = luma;
      if (colour) {
        const int Y = int(luma) - 16;
        const int U = int(urow[c / 2]) - 128;
        const int V = int(vrow[c / 2]) - 128;
        int rc = (298 * Y + 409 * V + 128) >> 8;
        int gc = (298 * Y - 100 * U - 208 * V + 128) >> 8;
        int bc = (298 * Y + 516 * U + 128) >> 8;
        rc = rc < 0 ? 0 : (rc > 255 ? 255 : rc);
        gc = gc < 0 ? 0 : (gc > 255 ? 255 : gc);
        bc = bc < 0 ? 0 : (bc > 255 ? 255 : bc);
        // The guest's 8_8_8_8 surface is BGRA in memory (as the present path writes it): blue, green, red, alpha.
        red = uint8_t(rc);
        green = uint8_t(gc);
        blue = uint8_t(bc);
      }
      uint8_t *texel = dst + (tiled ? UsmTiledOffset2D(uint32_t(c), uint32_t(r), pitch)
                                     : (size_t(r) * size_t(pitch) + size_t(c)) * 4u);
      // tw2de (2026-12-23, black menu): write guest-native byte order for the fetch endian, so
      // the uploader's SwapEndian + identity view sample (R,G,B,0xFF). The old [B,G,R,FF] under
      // endian 2 (8in32 reverse) sampled alpha = blue: a dark picture was invisible under
      // SrcAlpha blending however bright its RGB.
      switch (endian) {
      case 1: texel[0] = green; texel[1] = red; texel[2] = 0xFF; texel[3] = blue; break;
      case 2: texel[0] = 0xFF; texel[1] = blue; texel[2] = green; texel[3] = red; break;
      case 3: texel[0] = blue; texel[1] = 0xFF; texel[2] = red; texel[3] = green; break;
      default: texel[0] = red; texel[1] = green; texel[2] = blue; texel[3] = 0xFF; break;
      }
    }
  }
  // work837: the 48x48 white block this fill used to paint in the top-left
  // corner of every picture (a Dec-20 proving marker) is gone: it overwrote
  // real picture texels on every fill, with no flag to turn it off.
  if (g_guest_base != nullptr)
    rex::memory::MarkStoreCardsAt(g_guest_base, va, size_t(pitch) * 4u * size_t(rows));
  g_feed.filled = g_feed.pictures;
  g_feed.filled_va = va;
  g_feed.filled_pitch = pitch;
  g_feed.filled_height = height;
  g_feed.filled_tiled = tiled;
  g_feed.filled_endian = endian;
  static std::atomic<unsigned> said{0};
  if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
    char line[200];
    std::snprintf(line, sizeof(line), "usm hand-off: surface %08X filled with %dx%d (pitch %u texels, picture %llu, %s)",
                  va, w, rows, pitch, static_cast<unsigned long long>(g_feed.pictures), colour ? "colour" : "luma only");
    TW2_PortLog(line);
  }
  return true;
}

// tw2de (2026-12-21): the newest decoded picture as BGRA rows for the present path, which has its own texture and never
// touches guest memory. The picture is snapshotted under the feed's mutex and converted after the lock is released, so
// the decode thread is never held while 230 KB of colour maths runs. BT.601 limited range, as film is.
// How many pictures have been decoded: a cheap check for the present path, so it only converts when there is a new one.
extern "C" uint64_t TW2_UsmPictureSeq() {
  std::lock_guard lock(g_feed.mutex);
  return g_feed.have ? g_feed.pictures : 0;
}

// work953: pictures decoded so far, held or not. The finish watch counts
// progress/since-entry against this; TW2_UsmPictureSeq's 0-while-not-held
// is a present-path availability signal, not a counter (see
// EvaluateFinishWatch). Present/texture callers keep Seq unchanged.
extern "C" uint64_t TW2_UsmPicturePeak() {
  std::lock_guard lock(g_feed.mutex);
  return g_feed.pictures;
}

// tw2de (2026-12-23, intro stall): a new player entering status 5 must not inherit the previous
// movie's held picture or its one-shot take/fill gates (BI5). If no '@SFV' chunk has arrived for
// 2 s the feed is stale: drop the held picture and the decoder references with it. If video data
// is flowing right now (this player's own first chunks may already be in), keep the picture and
// only re-arm take/fill so a newly bound surface can receive the held picture once. The picture
// counter itself never resets: the finish watch counts since-entry against it.
extern "C" void TW2_UsmFeedResetForPlayer(uint32_t object) {
  std::lock_guard lock(g_feed.mutex);
  const auto now = std::chrono::steady_clock::now();
  const bool stale = g_feed.last_sfv.time_since_epoch().count() == 0 ||
                     now - g_feed.last_sfv > std::chrono::seconds(2);
  if (stale) {
    if (g_feed.movie.avctx != nullptr)
      avcodec_flush_buffers(g_feed.movie.avctx);
    g_feed.have = false;
    g_feed.w = g_feed.h = 0;
  }
  g_feed.taken = g_feed.filled = g_feed.pictures > 0 ? g_feed.pictures - 1 : 0;
  g_feed.taken_u = g_feed.taken_v = g_feed.taken_y = 0;  // work837: re-arm even for the same destination
  g_feed.filled_va = 0;
  static std::atomic<unsigned> said{0};
  if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
    char line[220];
    std::snprintf(line, sizeof(line),
                  "usm hand-off: feed reset for player %08X (stale %d, pictures %llu, have %d, rejected %llu)",
                  object, stale ? 1 : 0, static_cast<unsigned long long>(g_feed.pictures), g_feed.have ? 1 : 0,
                  static_cast<unsigned long long>(g_feed.rejected));
    TW2_PortLog(line);
  }
}

extern "C" void TW2_UsmCensus(uint64_t *sfv_chunks, uint64_t *chunk_reads, uint64_t *rejected,
                              int64_t *picture_age_ms, int64_t *sfv_age_ms) {
  std::lock_guard lock(g_feed.mutex);
  const auto now = std::chrono::steady_clock::now();
  auto age = [&now](std::chrono::steady_clock::time_point t) -> int64_t {
    return t.time_since_epoch().count() == 0
               ? -1
               : int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count());
  };
  if (sfv_chunks)
    *sfv_chunks = g_feed.sfv_chunks;
  if (chunk_reads)
    *chunk_reads = g_feed.chunk_reads;
  if (rejected)
    *rejected = g_feed.rejected;
  if (picture_age_ms)
    *picture_age_ms = age(g_feed.last_picture);
  if (sfv_age_ms)
    *sfv_age_ms = age(g_feed.last_sfv);
}

// work1012d (rebased work1015): SFA side for the movie-watch census;
// definition re-anchored after the stack's TW2_UsmCensus (work1009d
// rewrote the original context). No new state: g_feed.sfa_* already
// maintained by the stack.
extern "C" void TW2_UsmSfaCensus(uint64_t *sfa_chunks, uint64_t *sfa_bytes,
                                 int64_t *sfa_age_ms) {
  std::lock_guard lock(g_feed.mutex);
  if (sfa_chunks)
    *sfa_chunks = g_feed.sfa_chunks;
  if (sfa_bytes)
    *sfa_bytes = g_feed.sfa_bytes;
  if (sfa_age_ms)
    *sfa_age_ms =
        g_feed.last_sfa.time_since_epoch().count() == 0
            ? -1
            : int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - g_feed.last_sfa)
                          .count());
}

// work1002 census accessor (see tw2_audio_clock::Audio996UsmCensus).
extern "C" void TW2_UsmAudioCensus(
    tw2_audio_clock::Audio996UsmCensus *out) {
  if (out == nullptr)
    return;
  std::lock_guard lock(g_feed.mutex);
  const auto now = std::chrono::steady_clock::now();
  auto age = [&now](std::chrono::steady_clock::time_point t) -> int64_t {
    return t.time_since_epoch().count() == 0
               ? -1
               : int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count());
  };
  out->chunk_reads = g_feed.chunk_reads;
  out->sfv_chunks = g_feed.sfv_chunks;
  out->sfa_chunks = g_feed.sfa_chunks;
  out->sfa_bytes = g_feed.sfa_bytes;
  out->sfa_empty = g_feed.sfa_empty;
  out->sfa_len_max = g_feed.sfa_len_max;
  out->sfa_repeats = g_feed.sfa_repeats;
  out->other_chunks = g_feed.other_chunks;
  out->pictures = g_feed.pictures;
  // work1029c: -1 until this epoch's first '@SFA' (see
  // DecideStampAgeMs); the stamp is cleared at 'CRID'.
  out->sfa_age_ms = tw2_audio_clock::DecideStampAgeMs(
      g_feed.last_sfa.time_since_epoch().count() != 0,
      int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch())
                  .count()),
      int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                  g_feed.last_sfa.time_since_epoch())
                  .count()));
  out->picture_age_ms = age(g_feed.last_picture);
  out->sfa_hdr_ok = g_feed.sfa_hdr_ok;
  out->sfa_hdr_bad = g_feed.sfa_hdr_bad;
  out->sfa_type_stream = g_feed.sfa_type_stream;
  out->sfa_type_header = g_feed.sfa_type_header;
  out->sfa_type_end = g_feed.sfa_type_end;
  out->sfa_type_seek = g_feed.sfa_type_seek;
  out->sfa_padding_bytes = g_feed.sfa_padding_bytes;
  out->sfa_frame_time_last = g_feed.sfa_frame_time_last;
  out->sfa_frame_time_max = g_feed.sfa_frame_time_max;
  out->sfa_frame_rate_last = g_feed.sfa_frame_rate_last;
  out->first_sfa_ms = g_feed.first_sfa_ms;
  out->adx_magic = g_feed.adx_magic;
  out->adx_encoding = g_feed.adx_encoding;
  out->adx_block_size = g_feed.adx_block_size;
  out->adx_channels = g_feed.adx_channels;
  out->adx_sample_rate = g_feed.adx_sample_rate;
  out->adx_total_samples = g_feed.adx_total_samples;
  out->adx_version_flags = g_feed.adx_version_flags;
  out->sfa_stream_bytes = g_feed.sfa_stream_bytes;
  out->sfa_primary_stream_bytes = g_feed.sfa_primary_stream_bytes;
  out->sfa_primary_channel = g_feed.sfa_primary_channel;
  out->sfa_primary_frame_time_last =
      g_feed.sfa_primary_frame_time_last;
  out->sfa_channel_mask = g_feed.sfa_channel_mask;
  out->adx_channel = g_feed.adx_channel;
  out->adx_magic_channel = g_feed.adx_magic_channel;
  out->hca_version = g_feed.hca_version;
  out->hca_channels = g_feed.hca_channels;
  out->hca_sample_rate = g_feed.hca_sample_rate;
  out->hca_block_size = g_feed.hca_block_size;
  out->hca_block_count = g_feed.hca_block_count;
  out->sfa_epoch = g_feed.sfa_epoch;
  out->sfa_crid_chunks = g_feed.sfa_crid_chunks;
  out->codec_shape_channel = g_feed.codec_shape_channel;  // work1026c
  out->sfa_variant_chunks = g_feed.sfa_variant_chunks;  // work1027c
  out->sfa_variant_bytes = g_feed.sfa_variant_bytes;
  out->sfa_variant_mask = g_feed.sfa_variant_mask;
  out->sfa_crid_empty = g_feed.sfa_crid_empty;  // work1028c
}

// tw2de (2026-12-21): the conversion itself, with the row order the caller asks for.
bool Tw2UsmPictureBgraImpl(uint8_t *dst, uint32_t pitch_texels, uint32_t w, uint32_t h, uint64_t *seq, bool flip);

extern "C" bool TW2_UsmPictureBgra(uint8_t *dst, uint32_t pitch_texels, uint32_t w, uint32_t h, uint64_t *seq) {
  return Tw2UsmPictureBgraImpl(dst, pitch_texels, w, h, seq, false);
}

// tw2de (2026-12-21): the same picture with its rows the other way up, for the run where the presented movie came out
// upside down (the picture is top-down here, so whatever the scan-out quad expects is what differs). Behind
// tw2-present-movie-flip.txt, so the next run can have an upright picture without a second download.
extern "C" bool TW2_UsmPictureBgraFlip(uint8_t *dst, uint32_t pitch_texels, uint32_t w, uint32_t h, uint64_t *seq) {
  return Tw2UsmPictureBgraImpl(dst, pitch_texels, w, h, seq, true);
}

bool Tw2UsmPictureBgraImpl(uint8_t *dst, uint32_t pitch_texels, uint32_t w, uint32_t h, uint64_t *seq, bool flip) {
  static std::vector<uint8_t> snap[3];
  static int sw = 0, sh = 0;
  static uint64_t seen = 0;
  // work837: the conversion this gate last produced. Keying on the picture
  // alone meant a flip call (or a different output size/pitch) for a picture
  // already converted the other way returned false and its destination was
  // never filled. The snapshot holds that picture, so reconverting it with
  // the new parameters is exact.
  static bool seen_flip = false;
  static uint32_t seen_w = 0, seen_h = 0, seen_pitch = 0;
  // work918: residual of work837's one-shot-gate fix -- the destination
  // buffer itself was not keyed, so the same picture converted for a
  // second same-size/pitch/flip buffer returned false and left it stale.
  static const uint8_t *seen_dst = nullptr;
  bool fresh = false;
  {
    std::lock_guard lock(g_feed.mutex);
    if (!g_feed.have || g_feed.w <= 0 || g_feed.h <= 0 || dst == nullptr || w == 0 || h == 0)
      return false;
    fresh = g_feed.pictures != seen || flip != seen_flip || w != seen_w || h != seen_h ||
            pitch_texels != seen_pitch || dst != seen_dst;
    if (g_feed.pictures != seen) {
      snap[0] = g_feed.plane[0];
      snap[1] = g_feed.plane[1];
      snap[2] = g_feed.plane[2];
      sw = g_feed.w;
      sh = g_feed.h;
      seen = g_feed.pictures;
    }
    if (fresh) {
      seen_flip = flip;
      seen_w = w;
      seen_h = h;
      seen_pitch = pitch_texels;
      seen_dst = dst;
    }
    if (seq != nullptr)
      *seq = seen;
  }
  if (!fresh || sw <= 0 || sh <= 0)
    return false;
  const uint8_t *yp = snap[0].data(), *up = snap[1].data(), *vp = snap[2].data();
  const uint32_t cw = uint32_t(sw) / 2, ch = uint32_t(sh) / 2;
  for (uint32_t y = 0; y < h; ++y) {
    const uint32_t dy = flip ? (h - 1u - y) : y;
    const uint32_t sy = uint32_t(uint64_t(dy) * uint64_t(sh) / h);
    const uint32_t cy = sy / 2 < ch ? sy / 2 : (ch ? ch - 1 : 0);
    uint8_t *row = dst + size_t(y) * size_t(pitch_texels) * 4u;
    for (uint32_t x = 0; x < w; ++x) {
      const uint32_t sx = uint32_t(uint64_t(x) * uint64_t(sw) / w);
      const uint32_t cx = sx / 2 < cw ? sx / 2 : (cw ? cw - 1 : 0);
      const int Y = int(yp[size_t(sy) * size_t(sw) + sx]) - 16;
      const int U = int(cw ? up[size_t(cy) * size_t(cw) + cx] : 128) - 128;
      const int V = int(cw ? vp[size_t(cy) * size_t(cw) + cx] : 128) - 128;
      int r = (298 * Y + 409 * V + 128) >> 8;
      int g = (298 * Y - 100 * U - 208 * V + 128) >> 8;
      int b = (298 * Y + 516 * U + 128) >> 8;
      r = r < 0 ? 0 : (r > 255 ? 255 : r);
      g = g < 0 ? 0 : (g > 255 ? 255 : g);
      b = b < 0 ? 0 : (b > 255 ? 255 : b);
      uint8_t *texel = row + size_t(x) * 4u;
      texel[0] = uint8_t(b);
      texel[1] = uint8_t(g);
      texel[2] = uint8_t(r);
      texel[3] = 0xFF;
    }
  }
  return true;
}

// The chunk reader: the guest's own stream, one chunk at a time.
REX_EXTERN(__imp__sub_828B96B0);
extern "C" REX_FUNC(sub_828B96B0) {
  const uint32_t buf = ctx.r3.u32;
  if (g_guest_base == nullptr)
    g_guest_base = base;
  const uint32_t id_before = buf != 0 ? Ld32(base, buf) : 0;
  const uint32_t out_ptr = ctx.r5.u32;
  __imp__sub_828B96B0(ctx, base);
  const uint32_t payload = ctx.r3.u32;
  const uint32_t len = out_ptr != 0 ? Ld32(base, out_ptr) : 0;
  // tw2de (2026-12-23, intro stall): the id was read before the call, on the assumption the caller
  // pre-fills the header. Read it after too: when the callee filled the header, the after-value is
  // the chunk just read and the before-value is the previous occupant of the buffer - feeding on
  // that would feed audio payloads as video (and miss real video). A known CRI id after the call
  // wins; mismatches are logged capped so the next log proves which side was right.
  const uint32_t id_after = buf != 0 ? Ld32(base, buf) : 0;
  const bool after_known = id_after == kChunkSfv || id_after == 0x40534641u || id_after == 0x43524944u;
  // work837: any other CRI chunk type the callee wrote was misread as the
  // previous chunk's id (fed to FFmpeg after '@SFV', counted as ADX after
  // '@SFA'); a changed printable fourcc is the callee's header. Escape
  // tw2-usm-legacy-chunk-id.txt.
  static const bool legacy_chunk_id =
      TW2_FlagFilePresent("tw2-usm-legacy-chunk-id.txt");
  const uint32_t id =
      tw2_audio_clock::DecideChunkId(id_before, id_after, legacy_chunk_id);
  if (id_after != id_before && after_known) {
    static std::atomic<unsigned> mismatched{0};
    if (mismatched.fetch_add(1, std::memory_order_relaxed) < 16) {
      char line[180];
      std::snprintf(line, sizeof(line),
                    "usm chunk: id before %08X after %08X differ, trusting after (buffer %08X payload %08X length %u)",
                    id_before, id_after, buf, payload, len);
      TW2_PortLog(line);
    }
  }
  if (UsmHandoffOn() && buf != 0) {
    // the first few chunk ids, so a run that never matches '@SFV' says what the ids really are
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_add(1, std::memory_order_relaxed) < 6) {
      char line[170];
      std::snprintf(line, sizeof(line), "usm chunk: id %08X '%c%c%c%c' buffer %08X payload %08X length %u", id,
                    char(id >> 24), char(id >> 16), char(id >> 8), char(id), buf, payload, len);
      TW2_PortLog(line);
    }
  }
  // work918: census/stamps run even with the hand-off off (tw2-usm-off.txt
  // / tw2de_usm_ffmpeg 0, guest Sofdec decodes). Before, last_sfv was never
  // stamped in that mode, so sfv-age read -1 (video stopped) and no host
  // picture ever advanced: DecideStall force-finished a healthy
  // guest-decoded movie ~8 s into status 5, breaking the escape's
  // "guest decode exactly as it was" contract and poisoning that A/B.
  // Only the FFmpeg feed below stays gated.
  {
    static std::atomic<uint64_t> calls{0};
    const uint64_t n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    {
      std::lock_guard lock(g_feed.mutex);
      ++g_feed.chunk_reads;
      if (id == 0x43524944u && (payload == 0 || len == 0)) {
        // work1028c: empty 'CRID' poll, not a movie header
        // (see DecideSfaEpochReset); counted, identity kept.
        ++g_feed.sfa_crid_empty;
      } else if (tw2_audio_clock::DecideSfaEpochReset(id, payload,
                                                       len)) {
        // work1024c: new movie. Reset census IDENTITY only
        // (primary track, mask, frame_time, codec latch/attempts,
        // len-max, repeat shape); cumulative totals keep counting
        // so rate deltas stay readable. Log-only, no guest state.
        ++g_feed.sfa_crid_chunks;
        ++g_feed.sfa_epoch;
        g_feed.sfa_primary_channel = -1;
        g_feed.sfa_primary_frame_time_last = -1;
        g_feed.sfa_primary_stream_bytes = 0;
        g_feed.sfa_channel_mask = 0;
        g_feed.sfa_frame_time_last = -1;
        g_feed.sfa_frame_time_max = -1;
        g_feed.sfa_frame_rate_last = -1;
        g_feed.sfa_len_max = 0;
        g_feed.last_sfa_payload = 0;
        g_feed.last_sfa_len = 0;
        g_feed.adx_magic = -1;
        g_feed.adx_encoding = -1;
        g_feed.adx_block_size = -1;
        g_feed.adx_channels = -1;
        g_feed.adx_sample_rate = -1;
        g_feed.adx_total_samples = -1;
        g_feed.adx_version_flags = -1;
        g_feed.adx_channel = -1;
        g_feed.adx_magic_channel = -1;
        g_feed.hca_version = -1;  // work1025c: epoch identity too
        g_feed.hca_channels = -1;
        g_feed.hca_sample_rate = -1;
        g_feed.hca_block_size = -1;
        g_feed.hca_block_count = -1;
        g_feed.adx_header_seen = false;
        g_feed.adx_shape_seen = false;  // work1026c
        g_feed.codec_shape_channel = -1;
        g_feed.sfa_variant_mask = 0;  // work1027c epoch identity
        // work1026c: first_sfa_ms is identity too; unreset, a
        // second movie's first-sfa-rel read the first movie's.
        g_feed.first_sfa_ms = 0;
        // work1029c: last_sfa is the same identity (see
        // DecideStampAgeMs); unreset, sfa-age borrowed the
        // previous movie's last chunk. Census/log only --
        // last_sfv/last_picture stay for the stall watchdog.
        g_feed.last_sfa = {};
        for (int& attempts : g_feed.adx_header_attempts) attempts = 0;
      }
      else if (id == kChunkSfv) {
        ++g_feed.sfv_chunks;
        // work837: stamp arrival here, as '@SFA' below already does. Stamping
        // only on a successful FFmpeg send (FeedVideoChunk) made sfv-age grow
        // while sfv-chunks advanced whenever sends/rejects failed, and the
        // stall decision reads sfv-age as "video data stopped".
        // work918: an empty read (no payload/length, e.g. an EOF poll
        // carrying a stale id) is not video flow; counting it as arrival
        // refreshed sfv-age forever and suppressed the stall finish.
        if (payload != 0 && len != 0)
          g_feed.last_sfv = std::chrono::steady_clock::now();
      }
      else if (id == 0x40534641u) {
        ++g_feed.sfa_chunks;
        if (payload != 0 && len != 0) {
          g_feed.sfa_bytes += len;
          g_feed.last_sfa = std::chrono::steady_clock::now();
          if (g_feed.first_sfa_ms == 0) {
            g_feed.first_sfa_ms = int64_t(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    g_feed.last_sfa.time_since_epoch())
                    .count());
          }
          if (len > g_feed.sfa_len_max) g_feed.sfa_len_max = len;
          if (payload == g_feed.last_sfa_payload &&
              len == g_feed.last_sfa_len)
            ++g_feed.sfa_repeats;
          g_feed.last_sfa_payload = payload;
          g_feed.last_sfa_len = len;
          // work1017b: read the USM payload header the census
          // never read. Same guest-range precedent as
          // FeedVideoChunk (va >= 0x10000000, len cap); only the
          // first 24+32 bytes, only after shape validation, and
          // the codec header from stream chunks until it latches
          // (work1019b, see DecideCodecHeaderLatch). A payload
          // that does not validate is counted hdr_bad, never
          // interpreted.
          if (payload >= 0x10000000u && len <= (4u << 20)) {
            const uint8_t *hp = base + payload;
            const tw2_audio_clock::SfaPayloadHeader hdr =
                tw2_audio_clock::DecideSfaPayloadHeader(hp, len);
            if (!hdr.valid) {
              ++g_feed.sfa_hdr_bad;
            } else {
              ++g_feed.sfa_hdr_ok;
              g_feed.sfa_padding_bytes += hdr.padding_size;
              g_feed.sfa_channel_mask |=
                  tw2_audio_clock::DecideSfaChannelBit(hdr.channel);
              switch (hdr.payload_type) {
                case 0: {
                  ++g_feed.sfa_type_stream;
                  g_feed.sfa_frame_time_last =
                      int64_t(hdr.frame_time);
                  if (int64_t(hdr.frame_time) >
                      g_feed.sfa_frame_time_max)
                    g_feed.sfa_frame_time_max =
                        int64_t(hdr.frame_time);
                  g_feed.sfa_frame_rate_last =
                      int64_t(hdr.frame_rate);
                  // work1023c: stream-payload bytes + primary
                  // track split; avail excludes header/padding
                  // (validation proves offset+padding <= len).
                  {
                    const uint32_t stream_avail =
                        len - hdr.payload_offset - hdr.padding_size;
                    g_feed.sfa_stream_bytes += stream_avail;
                    if (g_feed.sfa_primary_channel < 0)
                      g_feed.sfa_primary_channel =
                          int64_t(hdr.channel);
                    if (int64_t(hdr.channel) ==
                        g_feed.sfa_primary_channel) {
                      g_feed.sfa_primary_stream_bytes += stream_avail;
                      g_feed.sfa_primary_frame_time_last =
                          int64_t(hdr.frame_time);
                    }
                  }
                  // work1019b: codec header lives here, not in
                  // the type-1 '@UTF' chunk (FFmpeg usmdec:
                  // first stream chunk is ADX extradata). Retry
                  // bounded; latch only on validated ADX / HCA.
                  // work1021c: avail excludes trailing padding
                  // (validation now proves offset+padding <=
                  // len); before, a short payload over long
                  // padding parsed ADX fields out of padding
                  // bytes and could latch on them.
                  const uint32_t avail =
                      len - hdr.payload_offset - hdr.padding_size;
                  // work1024c: budget is this track's own
                  // (hdr.channel < 32 by validation).
                  // work1026c: attempts run until a validated
                  // shape sits on the primary track (see
                  // DecideCodecHeaderAttemptForPrimary).
                  int& track_attempts =
                      g_feed.adx_header_attempts[hdr.channel];
                  const bool is_primary_track =
                      int64_t(hdr.channel) ==
                      g_feed.sfa_primary_channel;
                  const bool shape_on_primary =
                      g_feed.adx_shape_seen &&
                      g_feed.codec_shape_channel ==
                          g_feed.sfa_primary_channel;
                  if (tw2_audio_clock::
                          DecideCodecHeaderAttemptForPrimary(
                              shape_on_primary,
                              g_feed.adx_header_seen,
                              is_primary_track, track_attempts) &&
                      avail >= 20) {
                    const uint8_t *ap = hp + hdr.payload_offset;
                    const uint32_t magic =
                        tw2_audio_clock::ReadBe32(ap);
                    if (g_feed.adx_magic_channel < 0) {
                      tw2_audio_clock::NoteCodecMagic(
                          &g_feed.adx_magic, &g_feed.adx_magic_channel,
                          magic, hdr.channel);  // work1027c pair
                    }
                    ++track_attempts;
                    tw2_audio_clock::Audio996UsmCensus parsed;
                    const bool adx_valid =
                        tw2_audio_clock::DecideAdxHeader(ap, avail,
                                                         &parsed);
                    // work1025c: masked-magic HCA identity +
                    // fmt shape (see DecideHcaHeader); a keyed
                    // header latches and prices expected-rate
                    // instead of reading codec-void all movie.
                    tw2_audio_clock::Audio996UsmCensus parsed_hca;
                    const bool hca_valid =
                        tw2_audio_clock::DecideHcaHeader(ap, avail,
                                                         &parsed_hca);
                    // work1026c: a primary shape overwrites a
                    // non-primary one; storing a shape clears
                    // the other codec's fields, or the glue's
                    // adx-first expected-rate pick reads stale
                    // ADX fields over a primary HCA shape.
                    const bool store_shape =
                        (adx_valid || hca_valid) &&
                        tw2_audio_clock::DecideCodecShapeStore(
                            g_feed.adx_shape_seen, shape_on_primary,
                            is_primary_track);
                    if (store_shape && adx_valid) {
                      g_feed.hca_version = -1;
                      g_feed.hca_channels = -1;
                      g_feed.hca_sample_rate = -1;
                      g_feed.hca_block_size = -1;
                      g_feed.hca_block_count = -1;
                      tw2_audio_clock::NoteCodecMagic(
                          &g_feed.adx_magic, &g_feed.adx_magic_channel,
                          magic, hdr.channel);  // work1027c pair
                      g_feed.adx_encoding = parsed.adx_encoding;
                      g_feed.adx_block_size = parsed.adx_block_size;
                      g_feed.adx_channels = parsed.adx_channels;
                      g_feed.adx_sample_rate = parsed.adx_sample_rate;
                      g_feed.adx_total_samples =
                          parsed.adx_total_samples;
                      g_feed.adx_version_flags =
                          parsed.adx_version_flags;
                    }
                    if (store_shape && hca_valid) {
                      g_feed.adx_encoding = -1;
                      g_feed.adx_block_size = -1;
                      g_feed.adx_channels = -1;
                      g_feed.adx_sample_rate = -1;
                      g_feed.adx_total_samples = -1;
                      g_feed.adx_version_flags = -1;
                      g_feed.hca_version = parsed_hca.hca_version;
                      g_feed.hca_channels = parsed_hca.hca_channels;
                      g_feed.hca_sample_rate =
                          parsed_hca.hca_sample_rate;
                      g_feed.hca_block_size = parsed_hca.hca_block_size;
                      g_feed.hca_block_count =
                          parsed_hca.hca_block_count;
                    }
                    if (store_shape) {
                      g_feed.adx_shape_seen = true;
                      g_feed.codec_shape_channel =
                          int64_t(hdr.channel);
                    }
                    if (tw2_audio_clock::DecideCodecHeaderLatch(
                            magic, adx_valid || hca_valid) &&
                        (!g_feed.adx_header_seen || store_shape)) {
                      // work1026c: identity follows a stored
                      // (primary-overwriting) shape; a later
                      // non-stored latch never moves it.
                      tw2_audio_clock::NoteCodecMagic(
                          &g_feed.adx_magic, &g_feed.adx_magic_channel,
                          magic, hdr.channel);  // work1027c pair
                      g_feed.adx_channel = int64_t(hdr.channel);
                      g_feed.adx_header_seen = true;
                    }
                  }
                  break;
                }
                case 1:
                  // '@UTF' metadata table (FFmpeg usmdec), counted
                  // only; it never carries the codec header.
                  ++g_feed.sfa_type_header;
                  break;
                case 2: ++g_feed.sfa_type_end; break;
                default: ++g_feed.sfa_type_seek; break;
              }
            }
          } else {
            ++g_feed.sfa_hdr_bad;
          }
        } else {
          ++g_feed.sfa_empty;
        }
      }
      else if (const int64_t variant_track =
                   tw2_audio_clock::DecideSfaVariantTrack(id);
               variant_track >= 0) {
        // work1027c: language-track-shaped id (see census
        // fields). Counted apart from other_chunks, never fed
        // into sfa_*/primary/codec until a device log proves
        // the guest presents these as audio chunks.
        ++g_feed.sfa_variant_chunks;
        if (payload != 0 && len != 0)
          g_feed.sfa_variant_bytes += len;
        g_feed.sfa_variant_mask |=
            tw2_audio_clock::DecideSfaChannelBit(
                static_cast<uint32_t>(variant_track));
      } else
        ++g_feed.other_chunks;
    }
    if (n % 300 == 0) {
      uint64_t pictures = 0, sfv = 0, sfa = 0, sfa_bytes = 0, rejected = 0, rej_cap = 0, rej_nostart = 0, rej_send = 0;
      int64_t picture_age_ms = -1, sfv_age_ms = -1, sfa_age_ms = -1;
      {
        std::lock_guard lock(g_feed.mutex);
        pictures = g_feed.pictures;
        sfv = g_feed.sfv_chunks;
        sfa = g_feed.sfa_chunks;
        sfa_bytes = g_feed.sfa_bytes;
        rejected = g_feed.rejected;
        rej_cap = g_feed.rejected_cap;
        rej_nostart = g_feed.rejected_nostart;
        rej_send = g_feed.rejected_send;
        const auto now = std::chrono::steady_clock::now();
        if (g_feed.last_picture.time_since_epoch().count() != 0)
          picture_age_ms =
              int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - g_feed.last_picture).count());
        if (g_feed.last_sfv.time_since_epoch().count() != 0)
          sfv_age_ms = int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - g_feed.last_sfv).count());
        if (g_feed.last_sfa.time_since_epoch().count() != 0)
          sfa_age_ms = int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - g_feed.last_sfa).count());
      }
      char line[380];
      std::snprintf(line, sizeof(line),
                    "usm chunk: %llu reads so far, last id %08X length %u | census sfv %llu sfa %llu pictures %llu "
                    "rejected %llu (cap %llu nostart %llu send %llu) picture age %lld ms sfv age %lld ms "
                    "[adx752] sfa-bytes %llu sfa-age-ms %lld",
                    static_cast<unsigned long long>(n), id, len, static_cast<unsigned long long>(sfv),
                    static_cast<unsigned long long>(sfa), static_cast<unsigned long long>(pictures),
                    static_cast<unsigned long long>(rejected), static_cast<unsigned long long>(rej_cap),
                    static_cast<unsigned long long>(rej_nostart), static_cast<unsigned long long>(rej_send),
                    static_cast<long long>(picture_age_ms), static_cast<long long>(sfv_age_ms),
                    static_cast<unsigned long long>(sfa_bytes), static_cast<long long>(sfa_age_ms));
      TW2_PortLog(line);
    }
  }
  if (id == kChunkSfv && payload != 0 && len != 0 && UsmHandoffOn())
    FeedVideoChunk(base, payload, len);
}

// 0x828B9750 (a real .pdata start, called from 0x828ADBCC and 0x828AF03C) is where CRI submits a frame: it checks
// the descriptor's three planes are non-null, 32-byte aligned and distinct and both strides are 32-aligned, then copies
// the planes into the record at +0x13B0. Its r3 is the decoder context itself, so the object needs no guessing, and
// painting the descriptor's planes here puts the pattern in the frame that is about to be displayed.
REX_EXTERN(__imp__sub_828B9750);
extern "C" REX_FUNC(sub_828B9750) {
  static std::atomic<uint64_t> calls{0};
  const uint64_t n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t dec = ctx.r3.u32;
  const uint32_t desc = ctx.r5.u32;
  if (g_guest_base == nullptr)
    g_guest_base = base;
  if (n <= 3 || n % 120 == 0) {
    char line[260];
    std::snprintf(line, sizeof(line),
                  "movie submit: call %llu context %08X desc %08X planes %08X %08X %08X strides %u/%u",
                  static_cast<unsigned long long>(n), dec, desc, desc ? Ld32(base, desc + 0x20) : 0,
                  desc ? Ld32(base, desc + 0x24) : 0, desc ? Ld32(base, desc + 0x28) : 0,
                  desc ? Ld16(base, desc + 0x2c) : 0, desc ? Ld16(base, desc + 0x2e) : 0);
    TW2_PortLog(line);
  }
  // work837: the Dec-20 proving pattern used to paint over these planes on
  // every 60th submit that carried no new picture. It corrupted the guest's
  // own frame planes in the live path with no flag to stop it; gone.
  if (desc != 0 && UsmHandoffOn())
    WritePictureInto(base, desc);
  __imp__sub_828B9750(ctx, base);
}

extern "C" REX_FUNC(sub_828B2E68) {
  static std::atomic<uint64_t> calls{0};
  const uint64_t n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t player = ctx.r3.u32;
  const uint32_t a = player != 0 ? Ld32(base, player + 8) : 0;
  const uint32_t b = player != 0 ? Ld32(base, player + 0xbb8) : 0;
  if (n == 1 || n % 900 == 0) {
    char line[300];
    std::snprintf(line, sizeof(line),
                  "movie picture: call %llu player %08X | [player+8] %08X planes %08X %08X %08X pitch %u | "
                  "[player+bb8] %08X planes %08X %08X %08X pitch %u",
                  static_cast<unsigned long long>(n), player, a, a != 0 ? Ld32(base, a + kDecPlanes) : 0,
                  a != 0 ? Ld32(base, a + kDecPlanes + 4) : 0, a != 0 ? Ld32(base, a + kDecPlanes + 8) : 0,
                  a != 0 ? Ld16(base, a + kDecPitches + 2) : 0, b, b != 0 ? Ld32(base, b + kDecPlanes) : 0,
                  b != 0 ? Ld32(base, b + kDecPlanes + 4) : 0, b != 0 ? Ld32(base, b + kDecPlanes + 8) : 0,
                  b != 0 ? Ld16(base, b + kDecPitches + 2) : 0);
    TW2_PortLog(line);
  }
  // work837: no pattern paint here either (see the submit hook above); this
  // branch painted both candidate objects' planes every 60th play call.
  __imp__sub_828B2E68(ctx, base);
}
