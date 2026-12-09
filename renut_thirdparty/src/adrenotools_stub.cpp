// tw2de (2026-12-09, Android port): weak stand-in for libadrenotools' driver loader, which this port
// does not ship. vulkan_instance.cpp calls it only when the vulkan_android_custom_driver cvar names a
// driver directory, which is empty by default, so the only job here is to keep the plugin linkable and
// to fail with a name if someone does ask for a custom driver.
#include <cstdio>

extern "C" {

__attribute__((weak)) void* adrenotools_open_libvulkan(int /*dlopen_flags*/, int /*feature_flags*/,
                                                       void* /*tmpdir*/, const char* /*hook_dir*/,
                                                       const char* driver_dir,
                                                       const char* /*library_name*/,
                                                       const char* /*driver_name*/,
                                                       const char* /*driver_version*/) {
  std::fprintf(stderr,
               "adrenotools: this build has no libadrenotools, so the custom Vulkan driver in %s "
               "cannot be loaded; using the system driver\n",
               driver_dir ? driver_dir : "(none)");
  return nullptr;
}
}
