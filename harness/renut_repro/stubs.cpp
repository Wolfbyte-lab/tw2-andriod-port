// Tier 2/3 host repro stubs: the librexruntime / port-glue surface renut
// links against on Android, implemented for a headless Linux CI process.
// Each stub names what is off; nothing here may silently change renderer
// behaviour the test claims to exercise.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/frame_latency.h>

#include "renut_engine/gpu/backend/native_window.h"

// --- port seams -------------------------------------------------------------
extern "C" void TW2_PortLog(const char *msg) { std::fprintf(stderr, "TW2: %s\n", msg); }
extern "C" void TW2_AuditVulkanEntryPoints(void) {}
// Flag files: default all absent (phone test configuration). TW2_FLAG_<name>
// with non-alphanumerics as '_' overrides for A/B runs.
extern "C" bool TW2_FlagFilePresent(const char *name) {
  std::string key = "TW2_FLAG_";
  for (const char *p = name; *p; ++p)
    key += (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ? *p : '_';
  const char *v = std::getenv(key.c_str());
  return v && v[0] && v[0] != '0';
}
extern "C" void TW2_FlagFileStats(uint64_t *calls, uint64_t *probes) {
  // Harness stub above is uncached (fixtures toggle env mid-run and
  // expect immediate effect); the device TTL cache is F32-tested as
  // pure logic via src/tw2_flag_cache.h.
  if (calls) *calls = 0;
  if (probes) *probes = 0;
}
extern "C" const char *TW2_AppFilesDir(void) { return "."; }

// --- native window (headless: never called with TW2_RENUT_HEADLESS=1) -------
namespace renut::gpu {
bool GetNativeRenderWindow(plume::RenderWindow &out) {
  out = {};
  return false;
}
bool GetRenderWindowPixelSize(uint32_t &width, uint32_t &height) {
  width = 1280;
  height = 720;
  return true;
}
}  // namespace renut::gpu

// --- cvars declared in engine TUs, defined in the SDK on device -------------
REXCVAR_DEFINE_BOOL(log_diagnostics, false, "Logging", "Tier2/3 host stub");

// --- rex cvar registry --------------------------------------------------------
namespace rex::cvar {
namespace {
std::mutex &RegistryMutex() {
  static std::mutex m;
  return m;
}
std::vector<FlagEntry> &Registry() {
  static std::vector<FlagEntry> r;
  return r;
}
FlagEntry *Find(std::string_view name) {
  for (auto &e : Registry())
    if (e.name == name)
      return &e;
  return nullptr;
}
}  // namespace

std::vector<FlagEntry> &GetRegistry() { return Registry(); }

std::optional<size_t> RegisterFlag(FlagEntry entry) {
  std::lock_guard lock(RegistryMutex());
  if (Find(entry.name))
    return std::nullopt;
  Registry().push_back(std::move(entry));
  return Registry().size() - 1;
}
void UnregisterFlag(std::string_view name) {
  std::lock_guard lock(RegistryMutex());
  auto &r = Registry();
  for (auto it = r.begin(); it != r.end(); ++it)
    if (it->name == name) {
      r.erase(it);
      return;
    }
}
void FlagRegistrar::apply_(std::function<void(FlagEntry &)> fn) {
  if (owned_name_.empty())
    return;
  std::lock_guard lock(RegistryMutex());
  if (FlagEntry *e = Find(owned_name_))
    fn(*e);
}
bool SetFlagByName(std::string_view name, std::string_view value) {
  std::lock_guard lock(RegistryMutex());
  FlagEntry *e = Find(name);
  if (!e || !e->setter)
    return false;
  if (!e->setter(value))
    return false;
  e->source = Source::kRuntime;
  return true;
}
bool SetFlagFromCommandLine(std::string_view name, std::string_view value) {
  return SetFlagByName(name, value);
}
std::string GetFlagByName(std::string_view name) {
  std::lock_guard lock(RegistryMutex());
  FlagEntry *e = Find(name);
  return e && e->getter ? e->getter() : std::string{};
}
Source GetFlagSource(std::string_view name) {
  std::lock_guard lock(RegistryMutex());
  FlagEntry *e = Find(name);
  return e ? e->source : Source::kDefault;
}
bool InvokeCommand(std::string_view name, std::string_view args) {
  std::lock_guard lock(RegistryMutex());
  FlagEntry *e = Find(name);
  if (!e || e->type != FlagType::Command || !e->command_callback)
    return false;
  e->command_callback(args);
  return true;
}
template <>
bool Query<bool>(std::string_view name) {
  std::string v = GetFlagByName(name);
  return v == "true" || v == "1";
}
template <>
int32_t Query<int32_t>(std::string_view name) {
  return int32_t(std::strtol(GetFlagByName(name).c_str(), nullptr, 0));
}
template <>
int64_t Query<int64_t>(std::string_view name) {
  return int64_t(std::strtoll(GetFlagByName(name).c_str(), nullptr, 0));
}
template <>
uint32_t Query<uint32_t>(std::string_view name) {
  return uint32_t(std::strtoul(GetFlagByName(name).c_str(), nullptr, 0));
}
template <>
uint64_t Query<uint64_t>(std::string_view name) {
  return uint64_t(std::strtoull(GetFlagByName(name).c_str(), nullptr, 0));
}
template <>
double Query<double>(std::string_view name) {
  return std::strtod(GetFlagByName(name).c_str(), nullptr);
}
template <>
std::string Query<std::string>(std::string_view name) {
  return GetFlagByName(name);
}
std::vector<std::string> ListFlags() {
  std::lock_guard lock(RegistryMutex());
  std::vector<std::string> out;
  for (auto &e : Registry())
    out.push_back(e.name);
  return out;
}
std::vector<std::string> ListFlagsByCategory(std::string_view category) {
  std::lock_guard lock(RegistryMutex());
  std::vector<std::string> out;
  for (auto &e : Registry())
    if (e.category == category)
      out.push_back(e.name);
  return out;
}
std::vector<std::string> ListFlagsByLifecycle(Lifecycle lc) {
  std::lock_guard lock(RegistryMutex());
  std::vector<std::string> out;
  for (auto &e : Registry())
    if (e.lifecycle == lc)
      out.push_back(e.name);
  return out;
}
const FlagEntry *GetFlagInfo(std::string_view name) {
  std::lock_guard lock(RegistryMutex());
  return Find(name);
}
std::vector<std::string> GetPendingRestartFlags() { return {}; }
void ClearPendingRestartFlags() {}
void ResetToDefault(std::string_view name) {
  std::lock_guard lock(RegistryMutex());
  FlagEntry *e = Find(name);
  if (e && e->setter)
    e->setter(e->default_value);
}
void ResetAllToDefaults() {
  std::lock_guard lock(RegistryMutex());
  for (auto &e : Registry())
    if (e.setter)
      e.setter(e.default_value);
}
bool HasNonDefaultValue(std::string_view name) {
  std::lock_guard lock(RegistryMutex());
  FlagEntry *e = Find(name);
  return e && e->getter && e->getter() != e->default_value;
}
std::vector<std::string> ListModifiedFlags() {
  std::vector<std::string> out;
  for (auto &name : ListFlags())
    if (HasNonDefaultValue(name))
      out.push_back(name);
  return out;
}
std::string SerializeToTOML() { return {}; }
std::string SerializeToTOML(std::string_view) { return {}; }
void RegisterChangeCallback(std::string_view, ChangeCallback) {}
void UnregisterChangeCallbacks(std::string_view) {}
std::vector<std::string> Init(int, char **) { return {}; }
void LoadConfig(const std::filesystem::path &) {}
void ApplyEnvironment() {}
void FinalizeInit() {}
bool IsFinalized() { return true; }
void SaveConfig(const std::filesystem::path &) {}
}  // namespace rex::cvar

// --- frame latency probe (counters only) -------------------------------------
namespace rex::latency {
namespace {
std::atomic<uint64_t> g_swaps{0};
FrameReadDelayFunction g_delay_fn = nullptr;
}  // namespace
void NoteInputRead() {}
void NoteGuestSwap() { g_swaps.fetch_add(1, std::memory_order_relaxed); }
void NotePresented(uint64_t) {}
void NoteGpuDone(uint64_t) {}
uint64_t SwapCount() { return g_swaps.load(std::memory_order_relaxed); }
uint64_t InputTimeOf(uint64_t) { return 0; }
std::string Report() { return {}; }
void SetFrameReadDelayFunction(FrameReadDelayFunction fn) { g_delay_fn = fn; }
void BeforeInputRead() {
  if (g_delay_fn)
    (void)g_delay_fn();
}
}  // namespace rex::latency

// --- link closure: librexruntime / port glue not exercised headless ---------
// Everything below is inert or reports "off/absent" exactly as the phone's
// Vulkan path does (no guest, no language pack, no store cards, no movie
// files). The fabricated guest memory for Tier 3 installs itself through
// shared_kernel_state_ when that test lands; until then it stays null and
// no Tier 2 path dereferences it.
#include <filesystem>
#include <pthread.h>

#include <rex/filesystem.h>
#include <rex/runtime.h>
#include <rex/sys_counters.h>
#include <rex/system/kernel_state.h>
#include <rex/system/util/object_table.h>
#include <rex/system/xthread.h>

#include "renut_engine/cpu/tw2de_enhancements.h"
#include "renut_engine/cpu/tw2de_glyphs.h"
#include "renut_engine/cpu/tw2de_images.h"
#include "renut_engine/cpu/tw2de_texture_sources.h"
#include "renut_engine/gpu/backend/guest_gpu_memory.h"
#include "renut_engine/gpu/backend/guest_gpu_probe.h"

// Scene-size cvars (cpu/tw2de_scene_size.cpp on device): 0 = game's own.
REXCVAR_DEFINE_INT32(tw2de_scene_width, 0, "Game/Enhancements", "Tier2/3 host stub");
REXCVAR_DEFINE_INT32(tw2de_scene_height, 0, "Game/Enhancements", "Tier2/3 host stub");

bool FnxfXiiiLrLoadFadeHold() { return false; }
extern "C" uint64_t RexStoreCardsHostBytes(int) { return 0; }
extern "C" void *TW2_ResolveGuestFunction(uint32_t) { return nullptr; }
extern "C" uint32_t TW2_GraphicsInterruptCallback() { return 0; }
extern "C" uint32_t TW2_GraphicsInterruptContext() { return 0; }

namespace tw2de {
bool EnhancementActive(EnhancementGroup, bool own_key) { return own_key; }
bool GlyphsActive() { return false; }
void GlyphsPatchAtlas(uint8_t *, uint32_t, uint32_t) {}
bool ImagesActive() { return false; }
const std::vector<uint8_t> *ImagesPatch(uint8_t *, uint32_t, uint32_t, uint32_t, bool, uint32_t) {
  return nullptr;
}
uint32_t RenderHeight() { return 720; }
bool TextureSourcesOn() { return false; }
void TextureSourcesNoteUpload(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                              uint32_t, bool, uint64_t) {}
}  // namespace tw2de

namespace renut::gpu {
void GuestGpuProbeFrameLocked() {}
namespace guest_gpu {
void FrameLocked(VideoState &) {}
bool On() { return false; }
plume::RenderBuffer *Buffer() { return nullptr; }
void CleanForGpu(uint32_t, uint32_t) {}
void CleanForGpuNow(uint32_t, uint32_t) {}
void InvalidateAfterGpu(uint32_t, uint32_t) {}
bool InvalidateGpuCachesLocked(VideoState &) { return false; }
void NewDrawLocked() {}
Stats TakeStats() { return {}; }
}  // namespace guest_gpu
}  // namespace renut::gpu

namespace rex {
Runtime *Runtime::instance() { return nullptr; }
namespace filesystem {
std::filesystem::path GetExecutableFolder() { return std::filesystem::current_path(); }
}  // namespace filesystem
namespace syscount {
void Census(unsigned, uint64_t) {}
}  // namespace syscount
namespace runtime {
ThreadState *ThreadState::Get() { return nullptr; }
PPCFunc *ResolveIndirectFunction(uint32_t) { return nullptr; }
bool FunctionDispatcher::SetFunction(uint32_t, PPCFunc *) { return false; }
}  // namespace runtime
namespace kernel::xboxkrnl {
std::atomic<void (*)(uint32_t, uint32_t)> g_read_pre_observer{nullptr};
}  // namespace kernel::xboxkrnl
namespace memory {
// Tier 3 fabricated guest memory: one 512 MiB arena, virtual base ==
// physical base == arena, guest VA == arena offset, physical address ==
// guest VA (all < 0x20000000). Fixture region 0x08000000..0x0FFFFFFF is
// written directly by the harness; record heap bump-allocates from
// 0x10000000 (physical), virtual blocks from 0x18000000.
constexpr uint32_t kArenaBytes = 512u << 20;
uint8_t *g_arena = nullptr;
class FakeHeap : public BaseHeap {
 public:
  explicit FakeHeap(uint32_t base) : next_(base) {}
  bool Alloc(uint32_t size, uint32_t alignment, uint32_t, uint32_t, bool,
             uint32_t *out_address) override {
    const uint32_t align = alignment ? alignment : 16;
    const uint32_t at = (next_ + align - 1) & ~(align - 1);
    if (uint64_t(at) + size > kArenaBytes)
      return false;
    next_ = at + size;
    *out_address = at;
    return true;
  }

 private:
  uint32_t next_;
};
FakeHeap g_physical_heap(0x10000000), g_virtual_heap(0x18000000);
uint32_t Memory::HostToGuestVirtual(const void *host) const {
  const auto *p = static_cast<const uint8_t *>(host);
  return g_arena && p >= g_arena && p < g_arena + kArenaBytes ? uint32_t(p - g_arena) : 0;
}
const BaseHeap *Memory::LookupHeap(uint32_t address) const {
  return address && address < kArenaBytes ? &g_virtual_heap : nullptr;
}
BaseHeap *Memory::LookupHeapByType(bool physical, uint32_t) {
  return physical ? static_cast<BaseHeap *>(&g_physical_heap)
                  : static_cast<BaseHeap *>(&g_virtual_heap);
}
BaseHeap::BaseHeap()
    : memory_(nullptr), membase_(nullptr), heap_type_(), heap_base_(0), heap_size_(0),
      page_size_(4096), host_address_offset_(0), unreserved_page_count_(0) {}
BaseHeap::~BaseHeap() = default;
}  // namespace memory
namespace system {
KernelState *shared_kernel_state_ = nullptr;
int OpenMovieFiles() { return 0; }
memory::Memory *XObject::memory() const {
  return kernel_state_ ? kernel_state_->memory() : nullptr;
}
XObject::XObject(KernelState *ks, Type type) : kernel_state_(ks), type_(type) {}
XObject::~XObject() = default;
XThread::XThread(KernelState *ks) : XObject(ks, Type::Thread) {}
XThread::~XThread() = default;
void XThread::Execute() {}
X_STATUS XThread::Create() { return 0; }
void XThread::set_name(std::string_view) {}
XHostThread::XHostThread(KernelState *ks, uint32_t, uint32_t, std::function<int()> fn)
    : XThread(ks), host_fn_(std::move(fn)) {}
void XHostThread::Execute() {}
namespace util {
void ObjectTable::GetObjectsByType(XObject::Type,
                                   std::vector<object_ref<XObject>> *results) {
  if (results)
    results->clear();
}
}  // namespace util
}  // namespace system
}  // namespace rex

// thread_alloc.cpp's --wrap counterparts (src/renut_android_compat.cpp on
// device; that file needs android/log.h, so the forwarders live here).
extern "C" {
struct _reent;
void *__real_malloc(size_t size) { return std::malloc(size); }
void *__real_calloc(size_t count, size_t size) { return std::calloc(count, size); }
void *__real_realloc(void *ptr, size_t size) { return std::realloc(ptr, size); }
void __real_free(void *ptr) { std::free(ptr); }
int __real_pthread_mutex_lock(pthread_mutex_t *m) { return pthread_mutex_lock(m); }
void __real___malloc_lock(struct _reent *) {}
void *__real__malloc_r(struct _reent *, size_t size) { return std::malloc(size); }
void *__real__calloc_r(struct _reent *, size_t count, size_t size) {
  return std::calloc(count, size);
}
void *__real__realloc_r(struct _reent *, void *ptr, size_t size) {
  return std::realloc(ptr, size);
}
void *__real__memalign_r(struct _reent *, size_t align, size_t size) {
  void *p = nullptr;
  return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) == 0 ? p
                                                                                        : nullptr;
}
void __real__free_r(struct _reent *, void *ptr) { std::free(ptr); }
}  // extern "C"

// Hook-layer state the renderer reads (d3d/hooks/draw.cpp, query.cpp on
// device): no guest draws or occlusion queries headless, so both stay 0
// and the exclusion bracket is a no-op.
unsigned int g_tw2de_presented_va = 0;
namespace renut::gpu {
int g_tw2_open_queries = 0;
void OcclusionQueriesExcludeBeginLocked() {}
void OcclusionQueriesExcludeEndLocked() {}
namespace native {
void BlockOnFence(uint32_t, uint32_t) {}
}  // namespace native
}  // namespace renut::gpu

namespace rex {
namespace runtime {
ThreadState::~ThreadState() = default;
}  // namespace runtime
namespace memory {
// BaseHeap virtuals: no heap is ever allocated from headless; Tier 3's
// fabricated memory is plain arenas behind TranslateVirtual, not heaps.
void BaseHeap::Dispose() {}
bool BaseHeap::Alloc(uint32_t, uint32_t, uint32_t, uint32_t, bool, uint32_t *) { return false; }
bool BaseHeap::AllocFixed(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
bool BaseHeap::AllocRange(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool,
                          uint32_t *) {
  return false;
}
bool BaseHeap::AllocSystemHeap(uint32_t, uint32_t, uint32_t, uint32_t, bool, uint32_t *) {
  return false;
}
bool BaseHeap::Decommit(uint32_t, uint32_t) { return false; }
bool BaseHeap::Release(uint32_t, uint32_t *) { return false; }
bool BaseHeap::Protect(uint32_t, uint32_t, uint32_t, uint32_t *) { return false; }
std::unique_lock<rex::thread::GlobalCriticalMutex> BaseHeap::AcquireHostPageReconcileLock() const {
  return {};
}
}  // namespace memory
namespace system {
bool XThread::Save(stream::ByteStream *) { return false; }
}  // namespace system
}  // namespace rex

// Guest shader-create functions hooks/shader.cpp forwards to: no guest
// headless, never called by Tier 2/3 (records are fabricated directly).
extern "C" void __imp__sub_82D077A8(PPCContext &, uint8_t *) {}
extern "C" void __imp__sub_82D08138(PPCContext &, uint8_t *) {}

// Tier 3: install the fabricated guest memory (arena + Memory/KernelState
// storage). Only memory()/virtual_membase()/physical_membase() and the heap
// bump allocators are ever read; the rest of both objects stays zeroed.
#include <sys/mman.h>
extern "C" bool TW2_HostGuestMemoryInit() {
  using namespace rex::memory;
  if (g_arena)
    return true;
  void *arena = mmap(nullptr, kArenaBytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (arena == MAP_FAILED)
    return false;
  g_arena = static_cast<uint8_t *>(arena);
  alignas(Memory) static uint8_t memory_storage[sizeof(Memory)];
  alignas(rex::system::KernelState) static uint8_t kernel_storage[sizeof(rex::system::KernelState)];
  std::memset(memory_storage, 0, sizeof(memory_storage));
  std::memset(kernel_storage, 0, sizeof(kernel_storage));
  auto *memory = reinterpret_cast<Memory *>(memory_storage);
  memory->SetMembasesForHost(g_arena, g_arena);
  auto *kernel = reinterpret_cast<rex::system::KernelState *>(kernel_storage);
  kernel->SetMemoryForHost(memory);
  rex::system::shared_kernel_state_ = kernel;
  return true;
}
extern "C" uint8_t *TW2_HostGuestBase() { return rex::memory::g_arena; }
