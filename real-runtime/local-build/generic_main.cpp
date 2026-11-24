// Separate real SDK launcher prototype. Not connected to the old interpreter.
#include <rex/rex_app.h>
#include <rex/logging.h>
#include <rex/system/function_dispatcher.h>
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_joystick.h>
#include <cstring>
#include <jni.h>
#include <array>
#include <fstream>
#include <filesystem>
#include "sha256.h"
#include "plugin_loader.h"

namespace {
SDL_Joystick* touch_joystick = nullptr;
Tw2LocalPlugin& LocalPlugin() { static Tw2LocalPlugin plugin; return plugin; }
const Tw2LocalPluginV1& LocalDescriptor() {
  auto& plugin = LocalPlugin();
  if (!plugin.descriptor()) {
    const char* internal = SDL_GetAndroidInternalStoragePath();
    if (!internal) throw std::runtime_error("Internal app storage unavailable");
    std::string error;
    // Never load an arbitrary copied plugin. Match the completed local build marker
    // before dlopen, which itself executes native constructors.
    const auto directory = std::filesystem::path(internal) / "local-build";
    std::ifstream marker(directory / "local-build.sha256");
    std::string expected, input_digest;
    std::getline(marker, expected); std::getline(marker,input_digest);
    if (expected.size()!=64 || input_digest != "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0")
      throw std::runtime_error("Completed local build marker unavailable");
    std::ifstream binary(directory / "libtw2_local_game.so", std::ios::binary);
    if(!binary) throw std::runtime_error("Local build binary unavailable");
    sha256::SHA256 hash;std::array<char,65536> data;
    while(binary.read(data.data(),data.size()) || binary.gcount()) hash.add(data.data(),static_cast<size_t>(binary.gcount()));
    if(!binary.eof() || hash.getHash()!=expected) throw std::runtime_error("Local build output changed, refusing load");
    if (!plugin.Load(directory / "libtw2_local_game.so",error))
      throw std::runtime_error("Local game plugin unavailable: " + error);
  }
  return *plugin.descriptor();
}
void RecordEntryBoundary(const char* text) {
  const char* storage = SDL_GetAndroidExternalStoragePath();
  if (storage) { std::ofstream out(std::filesystem::path(storage) / "runtime-stage.txt", std::ios::trunc); out << text << "\n"; out.flush(); }
}
void ObserveGuestEntry(PPCContext& ctx, uint8_t* base) {
  RecordEntryBoundary("generated guest entry reached, no graphics or gameplay verified");
  LocalDescriptor().entry(ctx, base);
  RecordEntryBoundary("generated guest entry returned, no gameplay conclusion");
}
constexpr auto kOwnerHash = "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0";
class Tw2OwnerApp final : public rex::ReXApp {
 public:
  Tw2OwnerApp(rex::ui::WindowedAppContext& context)
      : rex::ReXApp(context, "tw2_owner", *LocalDescriptor().image) {}
  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& context) {
    return std::make_unique<Tw2OwnerApp>(context);
  }
 protected:
  // Last reached boundary only. Never labels thread creation or loading as gameplay.
  void RecordStage(std::string_view stage) {
    const char* storage = SDL_GetAndroidExternalStoragePath();
    if (!storage) return;
    const auto path = std::filesystem::path(storage) / "runtime-stage.txt";
    std::ofstream output(path, std::ios::trunc);
    output << stage << "\n";
    output.flush();
    REXLOG_INFO("TW2 stage: {}", stage);
  }
  void OnPostInitLogging() override { RecordStage("logging-ready, no XEX loaded"); }
  void OnPostSetup() override {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    jmethodID ready = cls ? env->GetMethodID(cls, "onNativeInputReady", "()V") : nullptr;
    if (ready) env->CallVoidMethod(activity, ready);
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      REXLOG_ERROR("Touch activation callback failed; native input not verified");
    }
    if (cls) env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
  }
  void OnPostLoadXexImage() override { RecordStage("XEX loaded, guest thread not started"); }
  void OnPostLaunchModule(rex::system::XThread*) override {
    RecordStage("guest thread created suspended, execution not yet observed");
    if (!runtime()->function_dispatcher()->SetFunction(0x82880808, &ObserveGuestEntry))
      throw std::runtime_error("Cannot install exact guest-entry observer; refusing unobserved launch");
  }
  void OnGuestThreadExit(rex::system::XThread*) override {
    RecordStage("main guest thread exited, no gameplay conclusion");
  }
  void OnPreSetup(rex::RuntimeConfig& config) override {
    config.gpu_plugin = "xenos"; // Fail on missing GPU plugin, no silent fake output.
  }
  void OnConfigurePaths(rex::PathConfig& paths) override {
    const char* storage = SDL_GetAndroidExternalStoragePath();
    if (!storage) throw std::runtime_error("App-owned Android storage unavailable");
    const std::filesystem::path root(storage);
    paths.game_data_root = root / "game";
    paths.user_data_root = root / "saves";
    paths.cache_root = root / "cache";
    paths.metadata_root = root / "metadata";
    paths.update_data_root.clear();
    paths.config_path = root / "tw2_owner.toml";
  }
  bool ConstructRuntime(const rex::PathConfig& paths) override {
    // Validate original input bytes before real runtime setup or module load.
    std::ifstream input(paths.game_data_root / "default.xex", std::ios::binary);
    if (!input) {
      RecordStage("blocked: no local default.xex");
      REXLOG_ERROR("No local default.xex in app-owned game folder; launch blocked");
      return false;
    }
    sha256::SHA256 hash;
    std::array<char, 65536> buffer;
    while (input.read(buffer.data(), buffer.size()) || input.gcount())
      hash.add(buffer.data(), static_cast<size_t>(input.gcount()));
    if (!input.eof() || hash.getHash() != kOwnerHash) {
      RecordStage("blocked: XEX read or exact hash mismatch");
      REXLOG_ERROR("XEX read/hash mismatch; exact-image launch blocked");
      return false;
    }
    RecordStage("exact XEX verified, constructing runtime");
    const bool ready = rex::ReXApp::ConstructRuntime(paths);
    if (!ready) RecordStage("runtime construction or XEX load failed, see local logs");
    return ready;
  }
};
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_port_witcher2_owner_GameActivity_nativeOpenTouchDevice(JNIEnv*, jclass) {
  if (touch_joystick && SDL_JoystickConnected(touch_joystick)) return JNI_TRUE;
  if (touch_joystick) { SDL_CloseJoystick(touch_joystick); touch_joystick = nullptr; }
  int count = 0;
  SDL_JoystickID* ids = SDL_GetJoysticks(&count);
  for (int i = 0; ids && i < count; ++i) {
    const char* name = SDL_GetJoystickNameForID(ids[i]);
    if (name && std::strcmp(name, "TW2 phone touch pad") == 0) {
      touch_joystick = SDL_OpenJoystick(ids[i]);
      break;
    }
  }
  SDL_free(ids);
  if (!touch_joystick) REXLOG_ERROR("Touch joystick could not open; overlay input stays disabled");
  return touch_joystick ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_owner_GameActivity_nativeCloseTouchDevice(JNIEnv*, jclass) {
  if (touch_joystick) { SDL_CloseJoystick(touch_joystick); touch_joystick = nullptr; }
}
REX_DEFINE_APP(tw2_owner, Tw2OwnerApp::Create)
