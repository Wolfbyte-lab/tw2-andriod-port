// Separate real SDK launcher prototype. Not connected to the old interpreter.
#include <rex/rex_app.h>
#include <rex/logging.h>
#include <SDL3/SDL_system.h>
#include <array>
#include <fstream>
#include <filesystem>
#include "sha256.h"
#include "tw2_probe_init.h"

namespace {
constexpr auto kOwnerHash = "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0";
class Tw2OwnerApp final : public rex::ReXApp {
 public:
  Tw2OwnerApp(rex::ui::WindowedAppContext& context)
      : rex::ReXApp(context, "tw2_owner", PPCImageConfig) {}
  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& context) {
    return std::make_unique<Tw2OwnerApp>(context);
  }
 protected:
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
      REXLOG_ERROR("No local default.xex in app-owned game folder; launch blocked");
      return false;
    }
    sha256::SHA256 hash;
    std::array<char, 65536> buffer;
    while (input.read(buffer.data(), buffer.size()) || input.gcount())
      hash.add(buffer.data(), static_cast<size_t>(input.gcount()));
    if (!input.eof() || hash.getHash() != kOwnerHash) {
      REXLOG_ERROR("XEX read/hash mismatch; exact-image launch blocked");
      return false;
    }
    return rex::ReXApp::ConstructRuntime(paths);
  }
};
}
REX_DEFINE_APP(tw2_owner, Tw2OwnerApp::Create)
