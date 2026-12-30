// tw2de (2026-12-14, Turnip import): opens a Vulkan driver from the app's own storage instead of the
// system one, using the vendored libadrenotools loader.
//
// The choice lives in <files_dir>/driver.cfg, one line:
//   system                    the phone's own driver (the default, and what every build before this did)
//   turnip                    <files_dir>/drivers/turnip/, holding libvulkan_freedreno.so and
//                             vulkan.adrenotools.json
//   <name>                    an imported version in <files_dir>/drivers/<name>/ (Drivers UI)
// No driver.cfg uses the bundled Turnip. An explicit custom choice that fails to load
// falls back to the bundled Turnip, never silently to the system driver.
#pragma once

#include <string>

namespace Tw2Turnip {

// Called once, first thing in nativeInit, before anything touches Vulkan. Returns true when a custom
// driver was opened and volk now points at it.
bool Initialize(const std::string& files_dir);

// One line naming the driver this boot is using, for the boot log.
std::string Status();

// Re-runs the search and says where the Turnip driver was found, or that it was not. Used by the button, so
// what it shows is what the loader would do, not a separate guess.
std::string Probe(const std::string& files_dir);

}  // namespace Tw2Turnip
