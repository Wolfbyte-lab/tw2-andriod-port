#pragma once
#include "plugin_api.h"
#include <filesystem>
#include <string>
class Tw2LocalPlugin {
 public:
  ~Tw2LocalPlugin();
  Tw2LocalPlugin() = default;
  Tw2LocalPlugin(const Tw2LocalPlugin&) = delete;
  Tw2LocalPlugin& operator=(const Tw2LocalPlugin&) = delete;
  bool Load(const std::filesystem::path& path, std::string& error);
  const Tw2LocalPluginV1* descriptor() const { return descriptor_; }
 private:
  void* handle_ = nullptr;
  const Tw2LocalPluginV1* descriptor_ = nullptr;
};
