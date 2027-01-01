// tw2de (2026-12-10): the "Graphics (test)" switch, and nothing else.
//
// Kept out of renderer_select.cpp so it needs no engine headers: the tw2de path
// only exists in builds with TW2_WITH_RENUT, and this file has to compile in
// every build (the legacy path links it too).
//
// Default is off. Nothing on the game's own path reads this flag: only the code
// right after the plume device is created asks, and only when the flag is on.
#include "tw2_graphics_selftest.h"

#include <android/log.h>
#include <sys/stat.h>
#include <sys/system_properties.h>

#include <atomic>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "tw2_flag_cache.h"
#include "tw2_log.h"

#define LOG_TAG "TW2GfxTest"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

std::mutex g_mutex;
std::string g_game_dir;
// work928: set once TW2_GraphicsTestSetGameDir registers the dir, so
// process-lifetime latches (flag fast-path escapes, inventory) are not
// taken from a search that could not see beside-default.xex yet.
std::atomic<bool> g_game_dir_registered{false};
// Flag-file answer cache + counters (tw2_flag_cache.h): calls are the
// per-draw/per-clear/per-resolve reads, probes the real stat() pairs.
tw2_flag_cache::Cache g_flag_cache;
std::atomic<uint64_t> g_flag_calls{0};  // mandate 1231: fast path counts too
uint64_t g_flag_probes = 0;
// work1045a flag latch (build700 flag_ms 2.9-3.4 ms/fr, ~12 probes/s
// at ~6.8 ms per probe episode incl. mutex queueing behind two FUSE
// stat()s held under g_mutex, re-entered every 250 ms TLS TTL expiry
// per thread/flag). Presence answers are launch configuration -- the
// inventory line and the settings panel already say restart after
// changing them, an audio change forces a process restart, and a
// second boot in one process restarts too -- so after the boot seal
// (TW2_LogFlagInventory, post-registration) each answer is probed
// once and latched for the process: no stat, no mutex, no clock on
// the steady-state ask. Epoch 0 = unsealed or escape
// tw2-no-flag-latch.txt present at seal (old 250 ms/1 s TTL behaviour
// whole); epoch > 0 = latched, bumped only if a different game dir
// registers, which clears the latched answers for re-probe under the
// new root. Pre-seal asks (launcher period, driver probe) keep the
// TTL behaviour, so a Reset/settings tap before Play is still seen;
// the seal clears both caches so latched answers are on-disk truth
// at boot, not a pre-tap TTL residue. Flag CONTENT
// (TW2_FlagFileRead: live volume, swapchain cap) is not latched.
std::atomic<uint64_t> g_flag_epoch{0};
bool g_flag_seal_done = false;  // under g_mutex
std::unordered_map<std::string, bool> g_latched_flags;  // under g_mutex
// Naming build: cumulative wall time inside TW2_FlagFilePresent (flag_ms in [move-root]).
std::atomic<uint64_t> g_flag_time_ns{0};
int64_t FlagNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
bool g_checked = false;
bool g_on = false;
const char* g_source = "none";

bool FileExists(const std::string& p) {
  if (p.empty()) return false;
  struct stat st{};
  return ::stat(p.c_str(), &st) == 0;
}

// work1045a: one real presence probe (beside default.xex, then
// Download), g_mutex NOT held across the FUSE stat()s -- holding it
// was the queueing half of the build700 flag_ms tax. The game dir is
// copied under the lock; a concurrent re-registration to a different
// dir bumps the epoch, and the caller discards a probe taken under
// the old root instead of latching it.
bool ProbeFlagFile(const char* name) {
  std::string game_dir;
  {
    std::lock_guard lock(g_mutex);
    game_dir = g_game_dir;
  }
  const std::string beside_game =
      game_dir.empty() ? std::string() : game_dir + "/" + name;
  const std::string in_download =
      std::string("/storage/emulated/0/Download/") + name;
  return FileExists(beside_game) || FileExists(in_download);
}

}  // namespace

// tw2de (2026-12-29, swapchain-cap size): the text of a flag file, from the same two places the flags are found in
// (beside default.xex, then /storage/emulated/0/Download/). One caller: the swapchain cap's fit size, which is a size
// the phone has to be told rather than a yes/no (src/renut_window.cpp reads tw2-swapchain-cap.txt, "WxH").
extern "C" bool TW2_FlagFileRead(const char* name, char* buf, unsigned long cap) {
  if (name == nullptr || name[0] == '\0' || buf == nullptr || cap < 2)
    return false;
  // work1045a: content is never latched (live volume re-reads this
  // every ~10 s), but g_mutex is no longer held across the FUSE
  // stat/fopen/fread: the pump's volume read could queue every
  // flag ask behind it. Copy the dir under the lock, IO outside.
  std::string game_dir;
  {
    std::lock_guard lock(g_mutex);
    game_dir = g_game_dir;
  }
  // work893: before registration g_game_dir is empty and beside_game was
  // "/<name>" at the filesystem root, not beside any game.
  const std::string beside_game = game_dir.empty() ? std::string() : game_dir + "/" + name;
  const std::string in_download = std::string("/storage/emulated/0/Download/") + name;
  for (const std::string* p : {&beside_game, &in_download}) {
    if (!FileExists(*p))
      continue;
    std::FILE* f = std::fopen(p->c_str(), "rb");
    if (f == nullptr)
      continue;
    const size_t n = std::fread(buf, 1, size_t(cap) - 1, f);
    std::fclose(f);
    // work806: an empty beside-game copy must not shadow a real
    // Download copy (the panel reads through empty files the same
    // way); fall through so both sides agree on the value.
    // work923: a whitespace-only copy (e.g. one blank line) shadowed
    // the same way: the panel's readFlagTextUncached skips blank
    // lines and falls through (work893), but this returned the blank
    // text, so a beside-game tw2-volume.txt containing only "\n"
    // made the panel show the Download volume while the pump's
    // sscanf failed and kept the 90% default. Fall through on
    // all-whitespace too; a value after blank lines is not
    // whitespace-only and still returns whole, as before.
    bool all_blank = true;
    for (size_t i = 0; i < n; ++i) {
      const char c = buf[i];
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        all_blank = false;
        break;
      }
    }
    if (all_blank)
      continue;
    buf[n] = '\0';
    return true;
  }
  return false;
}

extern "C" void TW2_GraphicsTestSetGameDir(const char* dir) {
  if (dir == nullptr || dir[0] == '\0') return;
  std::lock_guard lock(g_mutex);
  // work813: g_checked latches only the graphics-test answer
  // (g_on/g_source, read once per process). It must not block the
  // game-dir registration itself: TW2_FlagFilePresent/Read search
  // beside default.xex through g_game_dir for every flag, so a
  // registration arriving after the graphics test was first asked
  // used to be dropped for the whole process and every beside-game
  // flag (the settings panel's primary copy) was silently missed.
  // Cached flag answers expire within 1 s, so they self-heal.
  // work1045a: a registration to a DIFFERENT dir invalidates every
  // cached/latched answer (they were probed under the old root, or
  // with no beside-game root at all): clear both caches and bump
  // the epoch so thread-local entries re-probe. Same-dir
  // re-registration is a no-op, so a per-surface caller cannot
  // reintroduce the probe storm. First registration also clears
  // the TTL cache: beside-game flags are visible at once instead
  // of up to 1 s later (strictly fresher than the old self-heal).
  if (g_game_dir != dir) {
    g_game_dir = dir;
    g_flag_cache.Clear();
    g_latched_flags.clear();
    if (g_flag_epoch.load(std::memory_order_relaxed) != 0)
      g_flag_epoch.fetch_add(1, std::memory_order_acq_rel);
  }
  g_game_dir_registered.store(true, std::memory_order_release);
}

// tw2de (2026-12-18): the same file-or-property switch, for the two experiments on the black frame. A named flag file
// beside default.xex or in Download turns one on for that run; nothing else changes for a normal run.
// Mandate 1231 movement lane: the slow path below (mutex + string hash
// + two steady_clock reads + an atomic timer add) was paid on EVERY
// ask, and the renderer asks per draw/bind/clear/resolve -- flag_ms
// median 0.6 ms/frame in the 663 naming log is that tax. Call sites
// pass string literals, so a thread-local pointer-keyed cache (name
// verified by strcmp, 250 ms TTL) answers the steady state with no
// lock, no hash and no clock pair beyond one monotonic read. A flag
// toggled for a same-APK A/B is still seen within 250 ms (the slow
// cache's own TTL is 1 s) -- pre-seal or under the work1045a latch
// escape; post-seal answers latch for the process (restart to
// toggle, the stated contract). Escape tw2-no-flag-fastpath.txt.
bool FlagFilePresentSlow(const char* name);  // defined below
struct FlagFastEntry {
  const char* ptr = nullptr;
  char name[64] = {};
  bool present = false;
  int64_t expires_ms = 0;
  // work1045a: epoch the answer was taken under; 0 = pre-seal TTL
  // answer, >0 = latched answer (no expiry while epoch matches).
  uint64_t epoch = 0;
};
extern "C" bool TW2_FlagFilePresent(const char* name) {
  if (name == nullptr || name[0] == '\0')
    return false;
  // work928: the two escape latches below are static const, read on
  // the first ask. If that ask preceded game-dir registration (the
  // work893 late-registration shape), a beside-default.xex copy of
  // either escape was missed and latched off for the process, while
  // the panel/inventory showed it present. Until registration the
  // slow path answers (it searches Download, and beside-game once
  // registered); the statics initialise on the first ask after.
  if (!g_game_dir_registered.load(std::memory_order_acquire))
    return FlagFilePresentSlow(name);
  static const bool no_fast = FlagFilePresentSlow("tw2-no-flag-fastpath.txt");
  if (no_fast)
    return FlagFilePresentSlow(name);
  // Mandate 1231e movement: 88 distinct flag literals are asked across
  // draw/textures/queued, so the 32-entry direct-mapped cache collided
  // in steady state and fell back to the slow path (mutex + string hash
  // + clock pair) on the render thread. 256 entries with a mixed
  // pointer hash; the strlen(name) >= 64 pre-check is dropped (a longer
  // name truncates in the slot, strcmp then always misses and the slow
  // path answers, exactly as before). Call counting is thread-local,
  // flushed every 1024 hits, instead of one atomic RMW on a cache line
  // shared by guest and render threads per ask; TW2_FlagFileStats may
  // undercount by <1024 per thread (log-only). Escape
  // tw2-no-flag-wide-cache.txt restores the 32-entry table + hash.
  static const bool no_wide = FlagFilePresentSlow("tw2-no-flag-wide-cache.txt");
  thread_local FlagFastEntry entries[256];
  thread_local uint64_t pending_calls = 0;
  // work1045a: one atomic load names the mode. Latched (epoch > 0):
  // a matching entry answers with no clock read, no lock, no stat,
  // forever (until a different game dir bumps the epoch). Unsealed
  // or escape (epoch 0): the old 250 ms TTL, clock read included.
  const uint64_t epoch = g_flag_epoch.load(std::memory_order_acquire);
  const uintptr_t ptr = reinterpret_cast<uintptr_t>(name);
  FlagFastEntry* slot =
      &entries[no_wide ? ((ptr >> 4) & 31)
                       : (((ptr >> 4) ^ (ptr >> 12) ^ (ptr >> 20)) & 255)];
  if (slot->ptr == name && slot->epoch == epoch &&
      std::strcmp(slot->name, name) == 0 &&
      (epoch != 0 || FlagNowMs() < slot->expires_ms)) {
    if (++pending_calls >= 1024) {
      g_flag_calls.fetch_add(pending_calls, std::memory_order_relaxed);
      pending_calls = 0;
    }
    return slot->present;
  }
  const bool present = FlagFilePresentSlow(name);
  slot->ptr = name;
  std::strncpy(slot->name, name, sizeof(slot->name) - 1);
  slot->name[sizeof(slot->name) - 1] = '\0';
  slot->present = present;
  slot->expires_ms = FlagNowMs() + 250;
  // Stamp the epoch read BEFORE the slow probe: if the seal or a
  // dir change landed during it, this entry already mismatches and
  // the next ask re-probes instead of serving a pre-seal answer.
  slot->epoch = epoch;
  return present;
}

bool FlagFilePresentSlow(const char* name) {
  if (name == nullptr || name[0] == '\0')
    return false;
  const auto flag_t0 = std::chrono::steady_clock::now();  // naming build: flag_ms
  struct FlagTimer {
    std::chrono::steady_clock::time_point t0;
    ~FlagTimer() {
      g_flag_time_ns.fetch_add(
          uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count()),
          std::memory_order_relaxed);
    }
  } flag_timer{flag_t0};
  ++g_flag_calls;
  // work1045a latched mode: first ask per name probes once (mutex
  // dropped across the FUSE stat()s); every later ask, any thread,
  // is a map hit under the lock -- and the thread-local fast path
  // normally answers before even that. A probe taken while a
  // different game dir registered (epoch moved) is returned but
  // not latched, so the next ask re-probes under the new root.
  const uint64_t epoch = g_flag_epoch.load(std::memory_order_acquire);
  if (epoch != 0) {
    {
      std::lock_guard lock(g_mutex);
      const auto it = g_latched_flags.find(name);
      if (it != g_latched_flags.end())
        return it->second;
    }
    const bool present = ProbeFlagFile(name);
    std::lock_guard lock(g_mutex);
    ++g_flag_probes;
    if (g_flag_epoch.load(std::memory_order_relaxed) == epoch)
      g_latched_flags[name] = present;
    return present;
  }
  std::lock_guard lock(g_mutex);
  // Perf (2026-12-25, build 572 ~5 fps / 15 min loading): callers ask
  // per draw, per clear, per resolve and per texture bind (viewport
  // vte-ndc, force-opaque, COLOR-white, alpha-mask, exp-bias, clear
  // probes...), ~70-100 asks a frame at menu draw counts, scaling with
  // scene draw count. Uncached, every ask was a mutex, two string
  // allocations and two stat()s on Android FUSE storage (the game dir
  // itself is under Download), so each ask can cost a FUSE round trip
  // on the render thread. TTL-cache each answer for 1 s
  // (tw2_flag_cache.h, F32-tested in the host harness): a flag toggled
  // for a same-APK A/B still takes effect within a second, and the
  // steady state pays a hash lookup only.
  return g_flag_cache.Get(
      name, FlagNowMs(),
      [&] {
        const std::string beside_game = g_game_dir.empty() ? std::string() : g_game_dir + "/" + name;
        const std::string in_download = std::string("/storage/emulated/0/Download/") + name;
        return FileExists(beside_game) || FileExists(in_download);
      },
      &g_flag_probes);
}

// Cumulative flag reads vs real filesystem probes, for the present 1s
// tally: calls/s names the old stat-storm size, probes/s proves the
// cache bounds it to ~one per flag name per second.
// Naming build: cumulative flag-check wall ms ([move-root] flag_ms deltas).
extern "C" double TW2_FlagFileTimeMs() {
  return double(g_flag_time_ns.load(std::memory_order_relaxed)) / 1e6;
}

extern "C" void TW2_FlagFileStats(uint64_t* calls, uint64_t* probes) {
  std::lock_guard lock(g_mutex);
  if (calls) *calls = g_flag_calls.load(std::memory_order_relaxed);
  if (probes) *probes = g_flag_probes;
}

namespace {

// work1045a boot seal, called once from TW2_LogFlagInventory on its
// post-registration (latching) call -- i.e. after Play, with the
// panel's Reset/settings writes already on disk and the game dir
// known, before gameplay asks. Probes the escape once; unless it is
// present, clears both caches (latched answers must be on-disk
// truth at boot, not a launcher-period TTL residue) and publishes
// epoch 1. The inventory loop right after warms the latch for every
// registered flag. If inventory never runs registered, nothing
// seals and the old TTL behaviour stands whole (fail-safe); the
// [flag-latch] line's absence in a log names that. Adding/removing
// a presence flag after the seal -- panel Reset/settings mid-game,
// a hand file in Download, the escape itself -- applies on the
// next process start, which is the contract the panel and the
// inventory line already state; audio changes and second boots
// already force that restart. Content reads stay live (above).
void SealFlagLatch() {
  {
    std::lock_guard lock(g_mutex);
    if (g_flag_seal_done)
      return;
    g_flag_seal_done = true;
  }
  const bool escape = ProbeFlagFile("tw2-no-flag-latch.txt");
  {
    std::lock_guard lock(g_mutex);
    ++g_flag_probes;
    g_flag_cache.Clear();
    g_latched_flags.clear();
    if (!escape)
      g_flag_epoch.store(1, std::memory_order_release);
  }
  TW2_PortLog(escape ? "[flag-latch] OFF (tw2-no-flag-latch.txt at boot; "
                       "250ms/1s TTL probe behaviour restored)"
                     : "[flag-latch] ON (presence answers latched at boot "
                       "inventory; restart to change a flag, escape "
                       "tw2-no-flag-latch.txt)");
}

}  // namespace

// Batch 7 (audit I): boot flag inventory. A stale tw2-present-poison.txt left in
// Download silently changes a run and nothing logged it unless it engaged; now the
// configuration of every run is named in one capped block. Present = beside default.xex
// or in Download (TW2_FlagFilePresent), plus /data/local/tmp only for the
// audio/XMA switches that also search there (SwitchFilePresent in
// renut_host_glue.cpp). Flags are read at launch; changing one needs a restart.
extern "C" void TW2_LogFlagInventory(const char* driver_status) {
  static bool logged = false;
  {
    std::lock_guard lock(g_mutex);
    if (logged) return;
    // work928: do not latch an inventory taken before game-dir
    // registration: every beside-default.xex flag read absent, and
    // that wrong inventory was the run's only one. Log it (evidence
    // beats silence) but log again once registered.
    logged = !g_game_dir.empty();
  }
  // work1045a: the registered inventory is the boot seal point
  // (see SealFlagLatch); a pre-registration inventory must not seal
  // answers probed without the beside-game root. Sealing first
  // makes the loop below warm the latch with boot-truth answers.
  if (logged)
    SealFlagLatch();
  static const char* kFlags[] = {
      "tw2-audio-on.txt",          "tw2-audio-off.txt",       "tw2-audio-no-virtual.txt",
      "tw2-audio-60hz.txt",       "tw2-audio-virtual.txt",       "tw2-game-gamma.txt",
      "tw2-no-game-gamma.txt",     "tw2-present-checker.txt", "tw2-present-poison.txt",
      "tw2-present-movie-on.txt",  "tw2-present-movie-no-flip.txt",
      "tw2-magenta.flag",          "tw2-present-split.txt",   "tw2-force-opaque-blend.txt",
      "tw2-no-alpha-mask-rgb.txt", "tw2-no-alpha-test.txt",   "tw2-resolve-magenta.txt",
      "tw2-front-clear-magenta.txt", "tw2-skip-colour-clears.flag",
      "tw2-drop-movie-cover.flag", "tw2-frame-readback.flag", "tw2-single-draw-set.txt",
      "tw2-no-real-ssbo.txt",      "tw2-no-colour-handover.txt",
      "tw2-present-written-resolve-off.txt", "tw2-present-last-resolve-off.txt",
      "tw2-present-resolve-dest.txt", "tw2-usm-off.txt",      "tw2-graphicstest.flag",
      "tw2-rexruntime.flag",       "tw2-shader-hooks-off.txt",
      // BO2 translator A/B levers (xenos_glsl.cpp ApplyTranslatorFlagFiles):
      // named here so a stale one left in Download is visible in every log.
      "tw2-no-pred-select.txt",    "tw2-no-literals-cbuf.txt",
      "tw2-no-bool-spec.txt",
      "tw2-bind-fetch-window.txt",  // deleted path (batch 4); named so a stale file is visible
      // 572/573 opt-ins (escapes + diagnostics default OFF, picture proven):
      "tw2-force-opaque.txt",      "tw2-no-force-opaque.txt", "tw2-color-white.txt",
      "tw2-no-color-white.txt",    "tw2-alpha-mask-rgb.txt",  "tw2-census2.txt",
      "tw2-frame-content.txt",     "tw2-no-frame-content.txt", "tw2-texture-periodic.txt",
      "tw2-no-vte-ndc.txt",        "tw2-no-exp-bias.txt",
      // Perf round 2 opt-outs (dedupe + swapchain cap default ON):
      "tw2-no-resolve-dedupe.txt", "tw2-no-swapchain-cap.txt",   "tw2-no-present-snapshot.txt",
      // 607/608: the vs-space heuristic gate and the Vulkan Y-flip bundle;
      // both were missing here, so a log could not prove either was present.
      // 609: the skip-flat A/B flag, same reason.
      "tw2-vs-space.txt",          "tw2-vulkan-yflip.txt",
      "tw2-skip-flat-world.txt",
      // 610: yflip opt-out (default ON), sRGB present A/B, exp-adjust A/B.
      // tw2-vulkan-yflip.txt/tw2-vs-space.txt stay listed so a log proves the
      // stale files on device are harmless/inert.
      "tw2-no-vulkan-yflip.txt",   "tw2-srgb-output.txt",
      "tw2-no-exp-adjust.txt",
      // 631 fix-only escapes (all default ON; named so a stale escape is visible):
      "tw2-no-rt-hole-filler.txt", "tw2-no-world-priority.txt",
      "tw2-no-aniso-floor.txt",    "tw2-no-black-frame-guard.txt",
      "tw2-no-mrt-oc1-mask.txt", "tw2-no-gen-mips.txt",
      // 636 escapes (all default ON; named so a stale escape is visible):
      "tw2-no-ssbo-update-after-bind.txt", "tw2-no-world-hold.txt",
      "tw2-hash-every-frame.txt", "tw2-alias-decline-own-rt.txt",
      "tw2-gen-mips.txt", "tw2-world-hold.txt",
      // 639 movement-pacing escapes (all default ON):
      "tw2-no-present-early.txt", "tw2-no-held-present-skip.txt", "tw2-no-frame-pacing.txt", "tw2-no-mailbox.txt",
      // work697-move escape (default ON): Ensure command list before
      // acquiring the swapchain image (audit warning #2).
      "tw2-no-ensure-before-acquire.txt",
      // Root-fix movement: pacing/mailbox opt-ins + light-swap escape.
      "tw2-frame-pacing.txt", "tw2-mailbox.txt", "tw2-no-light-swap-hold.txt",
      // work867 foundation: slack-only interval-2 grid opt-in + escape.
      // work1009b: v2 pose-grid limiter + log-only census escape.
      "tw2-budget30.txt", "tw2-no-budget30.txt", "tw2-no-budget30-census.txt",
      // Root-fix blur: sampler LOD open escape.
      "tw2-no-mip-lod-open.txt",
      // Root-fix movement (post-647): frames-ahead-0 escape.
      "tw2-frames-ahead-1.txt", "tw2-frames-ahead-0.txt",
      // Mandate 1231d movement escapes (all default ON).
      "tw2-no-light-release.txt", "tw2-small-full-hash.txt",
      "tw2-no-tag-memo.txt",
      // Mandate 1231e movement escapes (all default ON).
      "tw2-no-flag-wide-cache.txt", "tw2-no-hot-flag-latch.txt",
      "tw2-no-sc-early-diff.txt",
      // Mandate 1231f movement escapes (all default ON).
      "tw2-no-vb-batch.txt", "tw2-no-env-latch.txt",
      "tw2-no-record-handoff.txt",
      // Mandate 1231g movement escape (default ON).
      "tw2-no-desc-batch.txt",
      // Checker BaseMap LOD open escape.
      "tw2-no-basemap-lod-open.txt",
      // Instinct 635 alias-recency escape (652).
      "tw2-no-alias-recency.txt", "tw2-no-fresh-rehash.txt",
      // 653 checker BaseMap gen-mips widening escape.
      "tw2-no-gen-mips-basemap.txt",
      // Build 653 AO normal unswap escape.
      "tw2-no-ao-normal-unswap.txt",
      // Build 653 Vulkan progressive-submit escape.
      "tw2-no-vulkan-progressive-submit.txt",
      // Build 654 checker escapes (alias refresh, gen-mips wide,
      // draw census log-only).
      "tw2-no-alias-refresh.txt", "tw2-no-gen-mips-wide.txt",
      "tw2-no-draw-census.txt",
      // Build 654 AO consts / wrong-draw / deferred-advance escapes+opt-ins.
      "tw2-no-ao-consts.txt", "tw2-no-cull.txt",
      "tw2-occlusion-zero.txt", "tw2-no-wrong-draw-log.txt",
      "tw2-no-deferred-advance.txt",
      // Naming build escapes/opt-ins (log-only + diagnostics default OFF):
      "tw2-no-move-root.txt", "tw2-callback-old-order.txt",
      "tw2-descriptor-rebind.txt", "tw2-no-ao-bind-id.txt",
      "tw2-no-fog-census.txt", "tw2-ao-force-one.txt",
      "tw2-gen-mips-override.txt", "tw2-no-thread-pin.txt",
      // work1045b: chained-BC1 sidecar opt-in (default OFF; census
      // log-only either way); Reset clears it.
      "tw2-gen-mips-bc1-chain.txt",
      "tw2-no-flag-fastpath.txt",
      // work1045a flag-latch escape (default ON; Reset clears it):
      "tw2-no-flag-latch.txt",
      // Build 664: AO-final floor opt-in (default OFF) + per-draw
      // diagnostics opt-in (diagnostics-off package default ON).
      "tw2-ao-final-floor.txt", "tw2-diag-draw.txt",
      // Build 665: AO-final floor default ON, escape:
      "tw2-no-ao-final-floor.txt",
      // Build 665: move-root opt-in (default OFF) + record publish escape:
      "tw2-move-root.txt", "tw2-record-publish-384.txt", "tw2-compile-wait.txt",
      // Build 666/668: the swapchain cap's fit size (a size, not a yes/no, read by TW2_FlagFileRead), the
      // scene-size logging hook's 1080 opt-in, and the scan-out filter escape. Named here so a size or an escape
      // left in Download is visible in the boot inventory instead of only in the line that acts on it.
      "tw2-swapchain-cap.txt", "tw2-scene-1080.txt", "tw2-no-present-lanczos.txt",
      // Mandate 1231e UI: explicit Lanczos opt-in (panel row + presets;
      // vetoes the boot-menu Upscaler cvar, escape above wins over it).
      "tw2-present-lanczos.txt",
      // Mandate scene-res: opt-in internal scene sizes (default OFF) + their kill-switch escape.
      "tw2-scene-504.txt", "tw2-scene-720.txt", "tw2-scene-900.txt",
      "tw2-no-scene-scale.txt",
      // Round690: host-side dynamic resolution opt-in + escape.
      "tw2-drs.txt", "tw2-no-drs.txt",
      // Muse's audio output slice (2026-12-29, 667): AAudio output and the XMA decoder, both opt-in.
      "tw2-audio-output.txt", "tw2-xma-on.txt", "tw2-xma-off.txt",
      "tw2-audio-no-boot-gate.txt",
      // AO resolve floor default ON, escape:
      "tw2-no-ao-resolve-floor.txt",
      // Mandate 1231 checker/haze escapes (normal gen-mips + aniso 8x
      // default ON):
      "tw2-no-gen-mips-normal.txt", "tw2-no-aniso-8x.txt",
      // Mandate 1231c checker/AO escapes (default ON; log-only watch):
      "tw2-no-gen-mips-bc2.txt", "tw2-no-gen-mips-small.txt",
      "tw2-no-gen-mips-large.txt", "tw2-no-ao-overwrite-watch.txt",
      // Mandate 1231d checker escapes (clamp256/strip gen-mips default ON):
      "tw2-no-gen-mips-clamp256.txt", "tw2-no-gen-mips-strip.txt",
      "tw2-no-gen-mips-deep.txt", "tw2-lighting-linear.txt",
      "tw2-no-lighting-linear.txt", "tw2-no-ao-chain-linear.txt",
      // Mandate 1231f checker/AO: gen-mips convergence escape
      // (default ON) + aniso-16x / mip-bias-plus opt-in A/Bs.
      "tw2-no-gen-mips-fast.txt", "tw2-aniso-16x.txt",
      // work700 alpha-spec func7 escape (default ON):
      "tw2-no-alpha-spec-vulkan.txt",
      // work701/868 EDRAM alias-clear census escape (log-only, default ON):
      "tw2-no-edram-clear-census.txt",
      // work727 record-preserve escape (opt-in, default OFF):
      "tw2-no-record-preserve727.txt",
      "tw2-mip-bias-plus.txt",
      // Mandate 1231g checker/haze/AO escapes (linear gen-mips,
      // NPOT gen-mips, point-bind guard; all default ON):
      "tw2-no-gen-mips-linear.txt", "tw2-no-gen-mips-npot.txt",
      "tw2-no-gen-mips-point-guard.txt",
      // Round691 texture lane: BC4/R8 BaseMap gen-mips (default ON).
      "tw2-no-gen-mips-basemap-single.txt",
      // work739 checker escape (chained-BC3 gen-mips default ON):
      "tw2-no-gen-mips-bc3-chain.txt",
      // work999 checker escape (bc3_chain deep cap default ON):
      "tw2-no-gen-mips-bc3-deep.txt",
      // work1017c checker escape (bc3 strip lift default ON):
      "tw2-no-gen-mips-bc3-strip.txt",
      // work733 semantic gen-mips admission escape (default ON).
      "tw2-no-gen-mips-semantic.txt",
      // Mandate 1231 movement: prebuild workers big/3 + wait budget
      // (default ON, escapes) and the older pipeline escapes that were
      // never inventoried (named so a stale one is visible):
      "tw2-prebuild-workers-little.txt", "tw2-prebuild-workers-2.txt",
      "tw2-prebuild-workers-4.txt", "tw2-utility-workers-float.txt",
      "tw2-no-async-wait-budget.txt", "tw2-no-async-wait.txt",
      "tw2-no-push-dedupe.txt", "tw2-no-texture-memo-2048.txt",
      "tw2-sync-pipelines.txt",
      // work873 streaming: pipeline-list fsync opt-in (default off;
      // render thread never fsyncs the list, see pipeline.cpp).
      "tw2-pipeline-list-fsync.txt",
      // Mandate 1231 audio stall survival + settings panel flags:
      "tw2-audio-stall-give-up.txt", "tw2-audio-quiet.txt",
      "tw2-audio-loud.txt", "tw2-no-utility-prewarm.txt",
      "tw2-present-stretch.txt", "tw2-present-ultrawide.txt",
      "tw2-volume.txt", "tw2-no-shadows.txt", "tw2-no-bloom.txt",
      "tw2-no-fxaa.txt",  // work872: guest FXAA off A/B (opt-in)
      // FSR 1 EASU scan-out opt-in + escape (2026-12-30, present-fsr1):
      "tw2-present-fsr1.txt", "tw2-no-present-fsr1.txt",
      // FSR 1 EASU+RCAS scan-out opt-in + escape + strength (2026-12-30,
      // present-rcas):
      "tw2-present-rcas.txt", "tw2-no-present-rcas.txt",
      "tw2-rcas-soft.txt", "tw2-rcas-sharp.txt",
      // Round691 present/HUD: whole-picture opt-in + FSR downscale
      // guard escape (both default-off, see present.cpp).
      "tw2-present-no-trim.txt", "tw2-present-fsr-downscale.txt",
      // Mandate 1231b audio recovery escapes (default ON, bounded):
      "tw2-audio-no-restart.txt", "tw2-xma-no-setup-retry.txt",
      "tw2-xma-no-write-replay.txt",
      // Mandate 1231c perf escapes (kick-gate + drain-spin, default ON):
      "tw2-no-kick-gate.txt", "tw2-no-drain-spin.txt",
      // Mandate 1231c audio escapes (quantum floor + soft clip default ON):
      "tw2-audio-no-quantum-floor.txt", "tw2-audio-hard-clamp.txt",
      // Mandate 1231d GPU tile mode (opt-in; escape wins over both):
      "tw2-gpu-sysmem.txt", "tw2-gpu-prefer-sysmem.txt",
      "tw2-gpu-by-region.txt", "tw2-no-gpu-sysmem.txt",
      // Mandate 1231e GPU pass-break escapes (default ON):
      "tw2-no-pass-merge.txt", "tw2-no-present-clear-load.txt",
      // work738 pass-merging defer (opt-in; escape wins):
      "tw2-pass-merge-defer.txt", "tw2-no-pass-merge-defer.txt",
      // work743 plume env-only opt-outs, now flag-bridged (default ON):
      "tw2-no-clear-load.txt", "tw2-no-lean-barrier.txt",
      "tw2-no-pass-accounting.txt",
      // Mandate 1231f GPU full-cover clear-load escapes (default ON):
      "tw2-no-resolve-clear-load.txt",
      "tw2-no-genmips-clear-load.txt",
      // Mandate 1231g GPU depth-resolve clear-load escape (default ON):
      "tw2-no-depth-clear-load.txt",
      // work689 movement/GPU escape (NONE load/store, default ON):
      "tw2-no-depth-words-none.txt",
      // work733 load/store contract escapes (all default ON):
      "tw2-no-discard-load733.txt", "tw2-no-store-discard733.txt",
      "tw2-no-clearonly-none733.txt", "tw2-no-renderarea733.txt",
      "tw2-no-by-region733.txt",
      // work733 pass census escape (log-only, default ON):
      "tw2-no-pass-census.txt",
      // Mandate 1231d audio escapes (dedupe/live-volume/pump-priority/
      // XMA pump backstop default ON):
      "tw2-audio-allow-duplicate-client.txt",
      "tw2-audio-no-live-volume.txt", "tw2-audio-no-pump-priority.txt",
      "tw2-xma-no-pump-setup.txt",
      // Mandate 1231e audio escapes/opt-in (refcount/callback-cache/
      // invalid-context guard/volume ramp default ON; usage-game opt-in):
      "tw2-audio-no-client-refcount.txt", "tw2-audio-no-callback-cache.txt",
      "tw2-xma-no-invalid-context-guard.txt", "tw2-audio-no-volume-ramp.txt",
      "tw2-audio-usage-game.txt",
      // Mandate 1231f audio escape/opt-in (register-log cadence default
      // ON; submit-index guard opt-in, default count-only):
      "tw2-audio-no-register-log-cadence.txt",
      "tw2-audio-submit-index-guard.txt",
      // Mandate 1231g audio escape (wrapped-cell reuse default ON):
      "tw2-audio-no-wrapped-cell-reuse.txt",
      // work689 audio escape (host-thread XMA construction default ON):
      "tw2-xma-construct-on-register.txt",
      // work693 audio escape (pump generation guard default ON):
      "tw2-audio-no-generation-guard.txt",
      // work694 audio escape (AllocateContext Setup wait default ON):
      "tw2-xma-no-alloc-wait.txt",
      // work695 audio escape (early XMA construction default ON):
      "tw2-xma-no-early-construct.txt",
      // work736 audio census escape (log-only, default ON):
      "tw2-audio-no-black-census.txt",
      // work746 audio escapes (boot-thread XMA construction and
      // movie finish for stalled status!=5, both default ON):
      "tw2-xma-no-boot-construct.txt",
      "tw2-movie-no-finish-nonfive.txt",
      // work696 audio escape (late-callback resync-to-now default ON):
      "tw2-audio-legacy-resync.txt",
      // Audit684/689: live flag reads never inventoried, so a stale
      // copy was invisible in the boot log (incl. the alpha-cutout
      // and MSAA opt-ins, which must stay opt-in).
      "tw2-alpha-cutout.txt", "tw2-export-shaders.txt",
      "tw2-exposure-shadow.txt", "tw2-full-hash.txt",
      "tw2-msaa-4x.txt", "tw2-msaa-on.txt",
      "tw2-no-ao-content.txt", "tw2-no-clear-depth-fix.txt",
      "tw2-no-depth-bias-dedupe.txt", "tw2-no-direct-rt-fresh.txt",
      "tw2-no-empty-hash-cache.txt", "tw2-no-full-hash.txt",
      "tw2-no-gpu-untile.txt", "tw2-no-hold-incomplete.txt",
      "tw2-no-lod-clamp.txt", "tw2-no-rehash.txt",
      "tw2-no-sign-format.txt", "tw2-no-small-producer-critical.txt",
      "tw2-no-untile-guard.txt", "tw2-no-update-after-bind.txt",
      "tw2-no-vblank-scale.txt", "tw2-present-no-wait.txt",
      // work695-move escapes (both default ON): vblank late-wake credit,
      // acquire semaphore slot on a no-draw swap.
      "tw2-no-vblank-debt.txt", "tw2-no-acquire-slot-fix.txt",
      "tw2-resolve-dedupe.txt", "tw2-sign-format.txt",
      "tw2-tonemap-consts.txt", "tw2-vblank-lead.txt",
      // work690-cpu escapes (all default ON): callback/swap/vblank
      // resolve cache, callback-thread idle sleep, job-help
      // empty-claim streak decay.
      "tw2-no-callback-resolve-cache.txt",
      "tw2-no-callback-idle-sleep.txt", "tw2-no-job-help-decay.txt",
      // work744 LRZ census escape (log-only, default ON).
      "tw2-no-lrz-census.txt",
      // work754 surface-transform census escape (log-only, default ON).
      "tw2-no-surface-transform-census.txt",
      // work755 robustness census escape (log-only, default ON).
      "tw2-no-robustness-census.txt",
      // work756 ps-mediump opt-in (default OFF).
      "tw2-ps-mediump.txt",
      // work757 vertex-expand census escape; work1035b opt-in
      // (log-only, default OFF, verdict collected on 698).
      "tw2-no-vertex-expand-census.txt",
      "tw2-vertex-expand-census.txt",
      // work758 unfetched-vertex census escape; work1035b opt-in.
      "tw2-no-unfetched-vertex-census.txt",
      "tw2-unfetched-vertex-census.txt",
      // work759 texsize census escape (log-only, default ON).
      "tw2-no-texsize-census.txt",
      // work760 hostcached census escape (log-only, default ON).
      "tw2-no-hostcached-census.txt",
      // work761 interp census escape (log-only, default ON).
      "tw2-no-interp-census.txt",
      // work762 vfetch census escape (log-only, default ON).
      "tw2-no-vfetch-census.txt",
      // work763 inert census escape; work1034b opt-in (default OFF
      // unless the inert skip it guards is enabled).
      "tw2-no-inert-census.txt",
      "tw2-inert-census.txt",
      // work764 packedfmt census escape (log-only, default ON).
      "tw2-no-packedfmt-census.txt",
      // work765 depth24 census escape (log-only, default ON).
      "tw2-no-depth24-census.txt",
      // work766 depth24 opt-in (default OFF; D24S8 depth on Vulkan).
      "tw2-depth24-vulkan.txt",
      // work767 tile census escape (log-only, default ON).
      "tw2-no-tile-census.txt",
      "tw2-tile-census.txt",  // work1018b opt-in
      // work768 stencil census escape (log-only, default ON).
      "tw2-no-stencil-census.txt",
      // work769 sparse census escape (log-only, default ON).
      "tw2-no-sparse-census.txt",
      // work1000 cached-stream exact-hash A/B (opt-in, default OFF):
      // off-thread verifier instead of per-kick exact hash.
      "tw2-no-exact-streams.txt",
      // work771 bufbar census escape (log-only, default ON).
      "tw2-no-bufbar-census.txt",
      // work1022b buffer read->read barrier drop (opt-in, default
      // OFF) + escape (escape wins).
      "tw2-bufbar-rr-drop.txt",
      "tw2-no-bufbar-rr-drop.txt",
      // work1023b plume state-cache escape (default ON).
      "tw2-no-plume-state-cache.txt",
      // work771 div census escape (log-only, default ON).
      "tw2-no-div-census.txt",
      // work771 alloc census escape (log-only, default ON).
      "tw2-no-alloc-census.txt",
      // work772 prim census escape (log-only, default ON).
      "tw2-no-prim-census.txt",
      "tw2-prim-census.txt",  // work1018b opt-in
      // work773 acmr census escape (log-only, default ON).
      "tw2-no-acmr-census.txt",
      "tw2-acmr-census.txt",  // work1017a opt-in
      // work774 deadattach census escape (log-only, default ON).
      "tw2-no-deadattach-census.txt",
      // work775 inertstate census escape (log-only, default ON).
      "tw2-no-inertstate-census.txt",
      "tw2-inertstate-census.txt",  // work1018b opt-in
      "tw2-texture-facts.txt",  // work1030b opt-in (probe default OFF)
      // work1001 frame timeline census escape (log-only, default ON).
      "tw2-no-frame-timeline.txt",
      // work776 degen census escape (log-only, default ON).
      "tw2-no-degen-census.txt",
      "tw2-degen-census.txt",  // work1017a opt-in
      // work777 cullnone census escape (log-only, default ON).
      "tw2-no-cullnone-census.txt",
      "tw2-cullnone-census.txt",  // work1031b opt-in
      "tw2-no-lrzsupp-census.txt",
      "tw2-lrzsupp-census.txt",  // work1031b opt-in
      // work783 earlyz census escape (log-only, default ON).
      "tw2-no-earlyz-census.txt",
      "tw2-earlyz-census.txt",  // work1018b opt-in
      // work806 registration gaps: live reads that were never
      // inventoried, so a stale copy was invisible in the boot log
      // (depth24-float decode escape, display-refresh escape,
      // movie-flip opt-in, vsync-timing diagnostic).
      "tw2-no-depth24-float.txt", "tw2-no-display-refresh.txt",
      "tw2-present-movie-flip.txt", "tw2-vsync-timing.txt",
      // work837 movie escape (chunk-id fix default ON; legacy
      // previous-chunk misread restored only by this flag).
      "tw2-usm-legacy-chunk-id.txt",
      // work872 sampler/haze: fetch-instruction census escape
      // (log-only, default ON; the work705 census never reached
      // the held stack) and gen-mips cap-guard escape (default
      // ON; capped binds keep their declared LOD range).
      "tw2-no-fetch-instr-census.txt", "tw2-no-gen-mips-cap-guard.txt",
      // work877 canonical 722-724 interpreter escapes (opt-in,
      // default OFF): fixed interpreter semantics + log-only
      // census are baseline; named here so stale copies are
      // visible in the present list.
      "tw2-no-interp722.txt", "tw2-no-census723.txt",
      "tw2-no-sem723.txt", "tw2-no-interp723.txt",
      // work724-memexport escape (opt-in, default OFF):
      // named here so a stale copy is visible in the
      // present list.
      "tw2-no-memexport724.txt",
      // work724-heartbeat escape (opt-in, default OFF):
      // named here so a stale copy is visible in the
      // present list.
      "tw2-no-heartbeat724.txt",
      // work1000 rehash-budget A/B (opt-in, default OFF): halves the
      // rotating full-rehash budgets, fresh uploads keep priority.
      "tw2-rehash-slow.txt",
      // work1011d registration gaps: held work1009a/1009d/1010a-f
      // escapes and opt-ins that were in neither the boot inventory
      // nor Reset, so a stale copy was invisible and survived Reset
      // (same class as work806). Inventory only; no behaviour change.
      "tw2-no-repeat-census.txt", "tw2-repeat-vulkan.txt",
      "tw2-audio-no-996-census.txt", "tw2-xma-alloc-wait-long.txt",
      "tw2-xma-boot-thread-priority.txt",
      "tw2-xma-construct-wait-long.txt", "tw2-no-desc-census.txt",
      "tw2-no-makekey-vulkan-skip.txt", "tw2-no-bind-census.txt",
      "tw2-no-sched-census.txt", "tw2-sched-boost.txt",
      // work1015: work1013a census escape (log-only, default ON) +
      // batch-bg opt-in (default OFF, own A/B; boost stays the
      // stack's tw2-sched-boost.txt above), and work1013c audio
      // escapes (restore blocking construct / vblank Setup). Reset
      // clears all four.
      "tw2-no-prio-census.txt", "tw2-prio-batch-bg.txt",
      // work1018c: uclamp_min opt-in A/B (default OFF, render/
      // record util_min=512 via sched_setattr, readback logged;
      // census itself is log-only default-on under the prio-census
      // escape above). Reset clears it.
      "tw2-uclamp-boost.txt",
      // work1019a: command-pool reset opt-in + escapes (census
      // log-only default ON). Reset clears all three.
      "tw2-cmdpool-reset.txt", "tw2-no-cmdpool-reset.txt",
      "tw2-no-cmdpool-census.txt",
      // work1020b: window frame-rate 60 opt-in + escape (default
      // OFF). Reset clears both.
      "tw2-window-framerate60.txt", "tw2-no-window-framerate60.txt",
      // work1021b: refresh-rate callback escape (default ON).
      "tw2-no-refresh-rate-cb.txt",
      "tw2-xma-deferred-construct-blocking.txt",
      "tw2-xma-setup-on-vblank.txt",
      "tw2-writewatch-census.txt", "tw2-no-camera-pose-census.txt",
      // work1033a registration: work1031d clip census escape +
      // work1032d edram census escape (log-only, default ON);
      // neither was in the boot inventory, so a stale copy was
      // invisible and survived Reset. Reset clears both.
      "tw2-no-clip1031-census.txt", "tw2-no-edram1032-census.txt",
      // work1034a registration: work1033d edram kept-PS census
      // escape (log-only, default ON); Reset clears it.
      "tw2-no-edram1033-census.txt",
      // work1036a registration: work1035d scissor census escape
      // (log-only, default ON); Reset clears it.
      "tw2-no-scissor1035-census.txt",
      // work1037a registration: work1036d interp census escape
      // (log-only, default ON); Reset clears it.
      "tw2-no-interp1036-census.txt",
      // work1038 registration: work1037d wrap census escape
      // (log-only, default ON); Reset clears it.
      "tw2-no-wrap1037-census.txt",
      // work1039a registration: work1038 param census escape
      // (log-only, default ON); Reset clears it.
      "tw2-no-param1038-census.txt",
      // work1040a registration: work1039d vgt census escape
      // (log-only, default ON); Reset clears it.
      "tw2-no-vgt1039-census.txt",
      // work1041 registration: work1040d dest census escape
      // (log-only, default ON); Reset clears it.
      "tw2-no-dest1040-census.txt",
      // work744 heartbeat rebase of work740 fold: work738
      // seven default-on fix escapes (decl-memo1028,
      // desc-bind1026, wordfx/hash-once1029, audio
      // stale-callback guard + start grace, XMA
      // boot-construct backoff) were still in neither the
      // boot inventory nor Reset at head 8f5bca1; Reset
      // clears all seven.
      "tw2-no-decl-memo.txt", "tw2-no-desc-bind-cache.txt",
      "tw2-no-wordfx-sparse.txt", "tw2-no-hash-once.txt",
      "tw2-audio-no-stale-callback-guard.txt",
      "tw2-audio-no-start-grace.txt",
      "tw2-xma-boot-construct-no-backoff.txt",
  };
  std::string present;
  std::string absent;
  for (const char* name : kFlags) {
    bool here = TW2_FlagFilePresent(name);
    if (!here) {
      // work806: only audio/XMA switches read /data/local/tmp
      // natively; counting it for every flag listed e.g. a tmp-only
      // tw2-no-shadows.txt as present while the renderer never saw
      // it, which can decisively mislead a baseline verdict.
      const bool tmp_counts =
          std::strncmp(name, "tw2-audio-", 10) == 0 ||
          std::strncmp(name, "tw2-xma-", 8) == 0;
      if (tmp_counts) {
        const std::string tmp = std::string("/data/local/tmp/") + name;
        here = FileExists(tmp);
      }
    }
    std::string& list = here ? present : absent;
    if (!list.empty()) list += ' ';
    list += name;
  }
  // Audit684/689: the absent list is ~4.8k chars at 197+ flags, so
  // the old single char[1400] line silently truncated it after ~59
  // flags and a log could not prove a later escape/opt-in was
  // absent. Emit both lists in capped chunks (present first, so
  // contamination is in the first lines) with part counts; no flag
  // semantics change.
  auto log_list = [](const char* label, const std::string& list) {
    const std::string body = list.empty() ? "none" : list;
    const size_t kChunk = 1100;
    size_t parts = 1;
    for (size_t at = 0; at < body.size();) {
      size_t end = body.find(' ', at + kChunk);
      if (end == std::string::npos) break;
      ++parts;
      at = end + 1;
    }
    size_t at = 0;
    for (size_t part = 0; part < parts; ++part) {
      size_t end = body.find(' ', at + kChunk);
      if (end == std::string::npos) end = body.size();
      char line[1400];
      std::snprintf(line, sizeof(line), "flag inventory: %s (%zu/%zu): %s",
                    label, part + 1, parts,
                    body.substr(at, end - at).c_str());
      TW2_PortLog(line);
      at = end + 1;
    }
  };
  log_list("present", present);
  log_list("absent", absent);
  char line[1400];
  std::snprintf(line, sizeof(line), "flag inventory: driver: %s (flags are read at launch; restart after changing them)",
                driver_status != nullptr && driver_status[0] != '\0' ? driver_status : "unknown");
  TW2_PortLog(line);
}

extern "C" bool TW2_GraphicsTestRequested() {
  std::lock_guard lock(g_mutex);
  if (g_checked) return g_on;
  // work893: do not latch a negative answer taken before the game dir was
  // registered (the work813 late-registration shape, for the graphics
  // test itself): beside-default.xex was searched as "/tw2-graphicstest
  // .flag" and the miss was then final for the process. A positive or a
  // post-registration answer still latches.
  g_checked = !g_game_dir.empty();

  char prop[PROP_VALUE_MAX] = {0};
  const int len = __system_property_get("debug.tw2.graphicstest", prop);
  if (len > 0 && std::strcmp(prop, "1") == 0) {
    g_on = true;
    g_source = "property debug.tw2.graphicstest";
  } else if (!g_game_dir.empty() && FileExists(g_game_dir + "/tw2-graphicstest.flag")) {
    g_on = true;
    g_source = "file beside default.xex";
  } else if (FileExists("/storage/emulated/0/Download/tw2-graphicstest.flag")) {
    g_on = true;
    g_source = "file in Download";
  }

  if (g_on) g_checked = true;
  LOGI("graphics test: %s (source: %s)", g_on ? "ON" : "off", g_source);
  return g_on;
}
