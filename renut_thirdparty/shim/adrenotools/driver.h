// tw2de (2026-12-09, Android port): the pinned SDK's vulkan_instance.cpp includes libadrenotools to
// support loading a custom Vulkan driver (Mesa Turnip) from the app's own storage. This port does not
// ship that loader, and the code path is dead unless the vulkan_android_custom_driver cvar names a
// driver directory, which is empty by default. This shim declares what that one call site needs, and
// src/rex_adrenotools_stub.cpp provides a weak definition so the plugin links and the path fails with
// a named log line instead of an unresolved symbol.
#pragma once

extern "C" {

// Bit flags for the feature_flags argument; only the custom-driver bit is referenced here.
#define ADRENOTOOLS_DRIVER_CUSTOM 1

void* adrenotools_open_libvulkan(int dlopen_flags, int feature_flags, void* tmpdir,
                                 const char* hook_dir, const char* driver_dir,
                                 const char* library_name, const char* driver_name,
                                 const char* driver_version);
}
