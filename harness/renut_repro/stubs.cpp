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
      e->setter(e.default_value);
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
