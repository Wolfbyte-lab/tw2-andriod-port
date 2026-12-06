// Stubs for engine symbols whose definitions live in tw2de's own app sources,
// which this port does not vendor. Each one is a debt marker: the comment says
// what is off because of it, so a later pass can grep "DEBT" and find them all.
//
// Everything here is on the low-settings path the port targets, which is why a
// stub rather than a port was the right call. Nothing here is on the boot path:
// the engine starts and renders without any of it.

#include <cstddef>
#include <cstdint>
#include <string_view>

// ---------------------------------------------------------------------------
// Render cvars.
//
// Declared by REXCVAR_DECLARE(type, name) in rex/cvar.h as
// "type& FLAGS_<name>_storage_()"; tw2de defines them with REXCVAR_DEFINE_* in
// its app sources. The values here are the defaults tw2de ships.
//
// tw2de_scene_width and tw2de_scene_height are NOT here: cpu/tw2de_scene_size.cpp
// defines them, and a second definition is a duplicate at link.
//
// DEBT: the render settings these carry are fixed rather than tunable, so the
// GPU-side tuning they gate cannot be changed from the cvar file. The port draws
// at its own fixed size, which is what the 540p target wants anyway.
// ---------------------------------------------------------------------------
namespace {

bool& StorageBool(bool& slot) { return slot; }
int32_t& StorageInt(int32_t& slot) { return slot; }

}  // namespace

static bool g_tw2de_gpu_blend_skip = false;
static bool g_tw2de_gpu_bool_spec = false;
static bool g_tw2de_gpu_robustness_off = false;
static bool g_tw2de_gpu_tess_grid = false;
static int32_t g_tw2de_background_compile_core = 0;

bool& FLAGS_tw2de_gpu_blend_skip_storage_() { return StorageBool(g_tw2de_gpu_blend_skip); }
bool& FLAGS_tw2de_gpu_bool_spec_storage_() { return StorageBool(g_tw2de_gpu_bool_spec); }
bool& FLAGS_tw2de_gpu_robustness_off_storage_() {
  return StorageBool(g_tw2de_gpu_robustness_off);
}
bool& FLAGS_tw2de_gpu_tess_grid_storage_() { return StorageBool(g_tw2de_gpu_tess_grid); }
int32_t& FLAGS_tw2de_background_compile_core_storage_() {
  return StorageInt(g_tw2de_background_compile_core);
}

// ---------------------------------------------------------------------------
// Diagnostics from tw2de's app sources.
//
// DEBT: the stall/dump diagnostics are gone, so a hang on device gives no thread
// dump or slot-wait note in the log. Nothing else depends on them; they only
// write log lines.
// ---------------------------------------------------------------------------
void FnxfXiiiLrDumpThreadStacks() {}

extern "C" void RexStallDumpNote(const char* note) { (void)note; }

// ---------------------------------------------------------------------------
// Store-card bookkeeping (tw2de_renderer_shared.cpp).
//
// DEBT: the store-card path is off, so the card shop's UI is not patched. The
// port does not ship tw2de's card art or its shop patch either.
// ---------------------------------------------------------------------------
extern "C" const bool g_tw2de_store_cards = false;

// ---------------------------------------------------------------------------
// The built-in GLSL header the Xenos shader path prepends to translated shaders
// (gpu/nx_shaders/xenos_glsl.cpp builds its string_view from these) now lives in
// src/xr_glsl_header_blob.cpp, generated from
// renut_thirdparty/include/xenosrecomp/shader_common_glsl.h by
// tools/gen_glsl_header.py. It used to be empty here, which meant every shader
// the translator emitted was missing its declarations.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Android content:// files (declared in tw2desdk/rex/filesystem.h, absent from
// the SDK runtime archive).
//
// DEBT: content:// URIs do not open, so anything the port loads has to come
// through its own VFS and the assets/game directories it mounts. Returning -1 is
// the documented failure for this call, and callers fall back to plain paths.
// ---------------------------------------------------------------------------
namespace rex::filesystem {

int OpenAndroidContentFileDescriptor(const std::string_view uri, const char* mode) {
  (void)uri;
  (void)mode;
  return -1;
}

}  // namespace rex::filesystem
// ---------------------------------------------------------------------------
// The console's own frame counter (declared inside renut_engine/perf/frame_stats.cpp).
//
// DEBT: the Switch build fed this counter from the present path so the console's
// Status Monitor and profiler could show FPS; it is a Horizon/NX runtime call and
// has no Android counterpart. tw2de's own profiler is separate and still gets its
// present (tw2de::profiler::RecordHostPresent above), so nothing in the Android
// build reads this counter. Cost at runtime: none today; if the status-monitor
// overlay is ever ported it will show a stale FPS from this path.
// ---------------------------------------------------------------------------
extern "C" void RexSwitchPerfCount(unsigned id) { (void)id; }
