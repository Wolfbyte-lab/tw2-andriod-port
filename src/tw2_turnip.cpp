// tw2de (2026-12-14, Turnip import): see tw2_turnip.h. The loader itself is libadrenotools, vendored at
// third_party/libadrenotools: it opens a driver .so from app storage inside its own linker namespace,
// which is the only way an Android app can use a Vulkan driver it did not ship in its lib directory.
//
// The bundled Turnip is the default driver. A missing driver.cfg, "bundled", and the legacy
// "system" value left by the old Driver button all mean the bundled Turnip; the phone's system
// driver is only the last resort if the bundled driver itself cannot be found or loaded (it lacks
// descriptorIndexing on this phone and crashes in vkCreateGraphicsPipelines, so it must never be
// chosen while a working bundled driver exists). Only an explicit imported-driver name in
// driver.cfg loads anything else, and even that falls back to the bundled Turnip on failure.
#include "tw2_turnip.h"

#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "tw2_log.h"

#include <vulkan/vulkan.h>

#if defined(TW2_WITH_ADRENOTOOLS) && TW2_WITH_ADRENOTOOLS
// The port's own shim header (renut_thirdparty/shim/adrenotools/driver.h) is on the include path and declares
// an older signature, so the vendored header is named by path.
#include "../third_party/libadrenotools/include/adrenotools/driver.h"
#endif

// Built by the engine's volk (renut_thirdparty/volk). It returns void, not a VkResult: volkInitializeCustom
// only stores the loader's entry point. Declaring it as returning int (which this file did until 2026-12-14)
// read whatever happened to be in the return register and treated that as a failure, so the port fell back to
// the system driver on every boot no matter how well the custom one had loaded.
extern "C" void volkInitializeCustom(void* (*get_instance_proc_addr)(void*, const char*));

namespace Tw2Turnip {
namespace {

std::string g_status = "driver not initialised yet (bundled Turnip is the default; "
                       "system driver only if the bundled one fails)";
// tw2de (2026-12-16): the sonames the driver asks for that are not on this phone, and the folder to put them in.
std::string g_missing;
std::string g_missing_dir;
// tw2de (2026-12-16): the driver this boot actually loaded, with its own soname and the entry it answered on.
std::string g_loaded;

// Every directory a driver may sit in, most specific first. The game folder is where a phone-only user can
// actually put a file; the others are there so a wrong folder depth is not a dead end.
std::string OwnLibDir();

std::vector<std::string> CandidateDirs(const std::string& files_dir, const std::string& choice) {
  const std::string game = "/storage/emulated/0/Download/1/Witcher2/";
  return {
      files_dir + "/drivers/" + choice + "/",
      game + "drivers/" + choice + "/",
      game + "drivers/",
      game,
      "/storage/emulated/0/Download/" + choice + "/",
      "/storage/emulated/0/Download/",
      "/sdcard/Download/1/Witcher2/drivers/" + choice + "/",
      // tw2de (2026-12-22): the driver that ships in the APK. It sits next to the port's own libraries, which is the
      // one place on the phone that needs no file manager, no download and no permission to reach.
      OwnLibDir().empty() ? std::string() : OwnLibDir() + "/",
  };
}

// The first candidate that holds the library, or an empty string. Every candidate is logged with what stat
// said about it, so a log line answers "why is it not found" without another build.
std::string FindDriver(const std::string& files_dir, const std::string& choice) {
  std::string found;
  for (const std::string& dir : CandidateDirs(files_dir, choice)) {
    const std::string path = dir + "libvulkan_freedreno.so";
    struct stat st {};
    const int rc = ::stat(path.c_str(), &st);
    if (rc == 0) {
      Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "driver found: %s (%lld bytes)", path.c_str(),
                    static_cast<long long>(st.st_size));
      if (found.empty())
        found = dir;
    } else {
      Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "no driver at %s (stat errno %d: %s)", path.c_str(), errno,
                    std::strerror(errno));
    }
  }
  return found;
}

// The directory this library was loaded from: the APK's lib/arm64-v8a. libadrenotools loads its hook
// libraries from there by name (libhook_impl.so, libmain_hook.so), so it has to be the same directory
// the app's own libraries came from, not a guess.
std::string OwnLibDir() {
  Dl_info info {};
  if (::dladdr(reinterpret_cast<void*>(&Tw2Turnip::Initialize), &info) == 0 || !info.dli_fname)
    return {};
  std::string path = info.dli_fname;
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

// tw2de (2026-12-16): what the driver needs before dlopen can succeed, and whether this phone has it.
//
// The log's first Turnip run ended in "dlopen failed: library \"libdrm.so.2\" not found: needed by
// .../libvulkan_freedreno.so in namespace vulkan.adreno.so". The hook that loads the driver builds a linker namespace
// whose only search paths are the driver's own directory and the app's native library directory (plus whatever the
// vendor namespace shares), so a dependency that is in neither can never be found - and dlopen only ever names the
// first one it trips over. Reading the driver's DT_NEEDED and checking each soname against those two directories and
// the system/vendor ones names every missing file at once, before the load is attempted.
// One DT_ tag's strings out of a shared object's dynamic section: DT_NEEDED gives the libraries it asks for, DT_SONAME
// the name it reports for itself.
std::vector<std::string> ReadDynamicStrings(const std::string& path, Elf64_Sxword tag) {
  std::vector<std::string> needed;
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f)
    return needed;
  Elf64_Ehdr eh {};
  if (std::fread(&eh, sizeof(eh), 1, f) != 1 || std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
      eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_shnum == 0) {
    std::fclose(f);
    return needed;
  }
  std::vector<Elf64_Shdr> sections(eh.e_shnum);
  if (std::fseek(f, static_cast<long>(eh.e_shoff), SEEK_SET) != 0 ||
      std::fread(sections.data(), sizeof(Elf64_Shdr), eh.e_shnum, f) != eh.e_shnum) {
    std::fclose(f);
    return needed;
  }
  Elf64_Shdr dynamic {};
  Elf64_Shdr dynstr {};
  bool have_dynamic = false, have_dynstr = false;
  for (const Elf64_Shdr& section : sections) {
    if (section.sh_type == SHT_DYNAMIC) {
      dynamic = section;
      have_dynamic = true;
      break;
    }
  }
  // 686 (685 device log): the first SHT_STRTAB is usually .shstrtab,
  // not .dynstr, so DT_NEEDED/DT_SONAME offsets read section-name
  // fragments ("17", "uuid", soname "larity.cached_size"). The dynamic
  // section's sh_link is the index of its string table by definition.
  if (have_dynamic && dynamic.sh_link < sections.size() &&
      sections[dynamic.sh_link].sh_type == SHT_STRTAB) {
    dynstr = sections[dynamic.sh_link];
    have_dynstr = true;
  }
  if (!have_dynamic || !have_dynstr) {
    std::fclose(f);
    return needed;
  }
  std::vector<Elf64_Dyn> entries(dynamic.sh_size / sizeof(Elf64_Dyn));
  if (std::fseek(f, static_cast<long>(dynamic.sh_offset), SEEK_SET) != 0 ||
      std::fread(entries.data(), sizeof(Elf64_Dyn), entries.size(), f) != entries.size()) {
    std::fclose(f);
    return needed;
  }
  for (const Elf64_Dyn& entry : entries) {
    if (entry.d_tag != tag)
      continue;
    if (std::fseek(f, static_cast<long>(dynstr.sh_offset + entry.d_un.d_val), SEEK_SET) != 0)
      continue;
    char name[256] = {};
    if (std::fgets(name, sizeof(name), f) == nullptr)
      continue;
    std::string soname(name);
    while (!soname.empty() && (soname.back() == '\n' || soname.back() == '\r'))
      soname.pop_back();
    if (!soname.empty())
      needed.push_back(soname);
  }
  std::fclose(f);
  return needed;
}

std::vector<std::string> ReadNeededDependencies(const std::string& path) {
  return ReadDynamicStrings(path, DT_NEEDED);
}

// What the file calls itself. A driver renamed to libvulkan_freedreno.so still reports its build's soname here, which is
// what a log needs to say which driver actually ran.
std::string ReadSoname(const std::string& path) {
  const std::vector<std::string> names = ReadDynamicStrings(path, DT_SONAME);
  return names.empty() ? std::string() : names.front();
}

// tw2de (2026-12-16): a driver on external storage cannot be loaded on this phone at all.
//
// The 14:36 and 14:38 runs both end the same way: avc denied { execute } for the driver in /storage/emulated/0/... (and
// for the libdrm.so.2 dropped beside it), "dlopen failed: couldn't map ... segment 1: Permission denied". MIUI mounts
// /storage through fuse without exec, so nothing on the player's Download folder can be mapped as code, however it is
// named. The app's own files directory is executable, and the loader already looks there first.
//
// So a driver found on external storage is copied into files/drivers/<choice>/ before it is handed to adrenotools,
// together with every other .so in the same folder (a driver's dependencies live beside it), and the private copy is
// what gets loaded. Nothing is deleted and the player's folder is untouched.
bool IsExternalStorage(const std::string& dir) {
  return dir.rfind("/storage/", 0) == 0 || dir.rfind("/sdcard/", 0) == 0;
}

bool MakeDirs(const std::string& path) {
  std::string partial;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') {
      if (partial.size() > 1)
        ::mkdir(partial.c_str(), 0700);
    }
    if (i < path.size())
      partial += path[i];
  }
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool CopyFileExecutable(const std::string& from, const std::string& to, long long* bytes_out) {
  std::FILE* in = std::fopen(from.c_str(), "rb");
  if (!in)
    return false;
  std::FILE* out = std::fopen(to.c_str(), "wb");
  if (!out) {
    std::fclose(in);
    return false;
  }
  std::vector<char> buffer(256 * 1024);
  long long total = 0;
  bool ok = true;
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), in)) > 0) {
    if (std::fwrite(buffer.data(), 1, read, out) != read) {
      ok = false;
      break;
    }
    total += static_cast<long long>(read);
  }
  std::fclose(in);
  std::fclose(out);
  if (!ok)
    return false;
  ::chmod(to.c_str(), 0755);  // it has to be executable, that is the whole point of the copy
  if (bytes_out)
    *bytes_out = total;
  return true;
}

// Copy the driver and its sibling libraries into files/drivers/<choice>/ and return that directory, or an empty string
// when the copy could not be made (the caller then keeps the source directory and the log says why it failed).
std::string StageDriver(const std::string& files_dir, const std::string& choice, const std::string& source_dir) {
  const std::string target_dir = files_dir + "/drivers/" + choice + "/";
  if (!MakeDirs(target_dir)) {
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "could not create %s, the driver stays where it is", target_dir.c_str());
    return {};
  }
  DIR* dir = ::opendir(source_dir.c_str());
  if (!dir) {
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "could not read %s (errno %d)", source_dir.c_str(), errno);
    return {};
  }
  bool copied_driver = false;
  while (const dirent* entry = ::readdir(dir)) {
    const std::string name = entry->d_name;
    if (name.size() < 4 || name.compare(name.size() - 3, 3, ".so") != 0)
      continue;
    const std::string from = source_dir + name;
    const std::string to = target_dir + name;
    long long bytes = 0;
    if (CopyFileExecutable(from, to, &bytes)) {
      Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "staged %s -> %s (%lld bytes)", from.c_str(), to.c_str(), bytes);
      if (name == "libvulkan_freedreno.so")
        copied_driver = true;
    } else {
      Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "could not copy %s to %s (errno %d)", from.c_str(), to.c_str(),
                    errno);
    }
  }
  ::closedir(dir);
  if (!copied_driver) {
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip",
                  "%s could not be copied into %s, so the driver is still read from external storage and cannot be "
                  "loaded there",
                  "libvulkan_freedreno.so", target_dir.c_str());
    return {};
  }
  return target_dir;
}

// Every directory the driver's namespace (or the vendor namespace it shares) can find a library in.
std::vector<std::string> DependencyDirs(const std::string& driver_dir, const std::string& hook_dir) {
  return {driver_dir, hook_dir, "/vendor/lib64/", "/vendor/lib64/hw/", "/system/lib64/", "/system/lib64/hw/",
          "/odm/lib64/", "/product/lib64/"};
}

// The sonames DT_NEEDED asks for that none of those directories holds, in the order the driver asks for them.
std::vector<std::string> MissingDependencies(const std::string& driver_lib, const std::string& driver_dir,
                                             const std::string& hook_dir) {
  std::vector<std::string> missing;
  const std::vector<std::string> dirs = DependencyDirs(driver_dir, hook_dir);
  for (const std::string& soname : ReadNeededDependencies(driver_lib)) {
    bool found = false;
    for (const std::string& dir : dirs) {
      if (::access((dir + soname).c_str(), F_OK) == 0) {
        found = true;
        break;
      }
    }
    if (!found)
      missing.push_back(soname);
  }
  return missing;
}

std::string JoinNames(const std::vector<std::string>& names) {
  std::string joined;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i)
      joined += ", ";
    joined += names[i];
  }
  return joined;
}

// Reserved driver.cfg values are matched case-insensitively: the file may have been written by
// an old build or by hand ("System", "SYSTEM"), and a case variant must not resurrect the
// system-driver trap. Imported driver folder names keep their exact case.
bool IsReservedChoice(const std::string& choice, const char* reserved) {
  size_t i = 0;
  for (; reserved[i] != '\0'; ++i) {
    if (i >= choice.size())
      return false;
    char c = choice[i];
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
    if (c != reserved[i])
      return false;
  }
  return i == choice.size();
}

std::string ReadConfig(const std::string& files_dir) {
  const std::string path = files_dir + "/driver.cfg";
  std::FILE* f = std::fopen(path.c_str(), "re");
  if (!f)
    return {};
  char line[256] = {};
  const bool got = std::fgets(line, sizeof(line), f) != nullptr;
  std::fclose(f);
  if (!got)
    return {};
  std::string value(line);
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' '))
    value.pop_back();
  const auto first = value.find_first_not_of(" \t");
  if (first == std::string::npos)
    return {};
  return value.substr(first);
}

}  // namespace

namespace {
// Settings/Drivers UI (2026-12-30): forced_choice "bundled" is the safe
// fallback after an explicit custom choice fails to load. Before this, a
// bad imported driver meant the system driver and a black screen with no
// way back except deleting driver.cfg by hand - the Driver button trap.
bool InitializeInternal(const std::string& files_dir, const std::string& forced_choice) {
  std::string choice = forced_choice.empty() ? ReadConfig(files_dir) : forced_choice;
  // Legacy migration (2026-12-30): driver.cfg saying "system" is a leftover of the old Driver
  // button, not a choice the current UI can make or undo (the screen is black on the system
  // driver, so there is no UI to tap). It is treated exactly like "bundled" here, and Java
  // deletes/rewrites the file in onCreate; this native side is the belt to that braces, so the
  // migration holds even if the file could not be rewritten.
  const bool legacy_system = forced_choice.empty() && IsReservedChoice(choice, "system");
  const bool wants_bundled = choice.empty() || IsReservedChoice(choice, "bundled") || legacy_system;
  // tw2de (2026-12-23, external Turnip shadowing): true only when the bundled APK driver is the
  // one being loaded, never for an explicit imported-driver choice from driver.cfg.
  bool bundled_fallback = forced_choice == "bundled" || wants_bundled;
  std::string bundled_dir;
  // tw2de (2026-12-22): the APK carries a driver: use it. The renderer was written and tuned
  // against a driver of this kind; the phone's own lacks descriptorIndexing and crashes in
  // vkCreateGraphicsPipelines. Only an explicit imported-driver name in driver.cfg loads
  // anything else; "system" no longer wins over the bundled driver.
  if (wants_bundled || bundled_fallback) {
    const std::string own = OwnLibDir();
    if (!own.empty()) {
      const std::string bundled = own + "/libvulkan_freedreno.so";
      struct stat st {};
      if (::stat(bundled.c_str(), &st) == 0) {
        choice = "turnip";
        bundled_fallback = true;
        bundled_dir = own + "/";
        Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip",
                      "%s: the APK carries a driver (%s, %lld bytes); using the bundled Turnip "
                      "for this boot",
                      legacy_system ? "driver.cfg says system (legacy): migrated to bundled Turnip"
                                    : "no imported driver chosen",
                      bundled.c_str(), static_cast<long long>(st.st_size));
      }
    }
  }
  if (wants_bundled && bundled_dir.empty()) {
    // The bundled driver is not in the APK lib dir (or that dir could not be worked out):
    // only now may the system driver be used, as the last resort.
    g_status = "system driver (last resort: bundled Turnip not found in the APK lib dir; "
               "driver.cfg said '" +
               (choice.empty() ? std::string("<none>") : choice) + "')";
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
    return false;
  }

  // Two places are searched, in this order: the app's own files directory, and the game folder the player
  // already uses, because on Android 13 the app's external directory is not reachable from a file manager
  // and dropping a file in Download/1/Witcher2/drivers/<name>/ is the only route a phone-only user has.
  // libadrenotools joins the directory and the library name itself, so the trailing slash is load-bearing:
  // without it the loader's own existence check looks for ".../turniplibvulkan_freedreno.so" and fails.
  // tw2de (2026-12-23, external Turnip shadowing): the bundled fallback means "the driver in the
  // APK", but FindDriver searched the game folder first, so an unknown external
  // drivers/turnip/libvulkan_freedreno.so silently shadowed the bundled one (a73c7c2 test: the
  // game-folder file loaded, not the APK's). When no driver.cfg made the choice, the bundled
  // OwnLibDir driver wins outright; an explicit driver.cfg choice keeps the full search, so a
  // user-supplied driver still works when they actually asked for it.
  std::string driver_dir;
  if (bundled_fallback) {
    driver_dir = bundled_dir;
    struct stat st {};
    const std::string bundled_lib = driver_dir + "libvulkan_freedreno.so";
    Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip",
                  "bundled fallback: using %s (%lld bytes, source bundled APK); external driver folders are "
                  "not searched without a driver.cfg",
                  bundled_lib.c_str(),
                  ::stat(bundled_lib.c_str(), &st) == 0 ? static_cast<long long>(st.st_size) : -1LL);
  } else {
    driver_dir = FindDriver(files_dir, choice);
  }
  const std::string tmp_dir = files_dir + "/drivers-tmp";
  if (driver_dir.empty()) {
    g_status = "system driver (" + choice + ": no libvulkan_freedreno.so in any of the searched folders, each one "
               "logged above with its stat errno)";
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
    return false;
  }
  // tw2de (2026-12-16): external storage is mounted without exec on this phone, so a driver found there is staged into
  // the app's own files directory first and the private copy is what gets loaded.
  if (IsExternalStorage(driver_dir)) {
    const std::string staged = StageDriver(files_dir, choice, driver_dir);
    if (!staged.empty()) {
      Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "loading the staged copy in %s instead of %s", staged.c_str(),
                    driver_dir.c_str());
      driver_dir = staged;
    }
  }
  const std::string driver_lib = driver_dir + "libvulkan_freedreno.so";

#if defined(TW2_WITH_ADRENOTOOLS) && TW2_WITH_ADRENOTOOLS
  ::mkdir(tmp_dir.c_str(), 0700);
  const std::string hook_dir = OwnLibDir();
  if (hook_dir.empty()) {
    g_status = "system driver (could not work out the app's native library directory)";
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
    return false;
  }

  // tw2de (2026-12-16): what the driver needs that this phone does not have, named before the load is attempted. The
  // loader's own error names only the first one it trips over ("libdrm.so.2 not found"), which is how two nights went
  // by with a driver that was never loaded while the HUD said Turnip. The two directories the hook's namespace can
  // search are the driver's own and the app's native library one, so a missing file has exactly one fix: put it in the
  // driver's folder.
  const std::vector<std::string> missing = MissingDependencies(driver_lib, driver_dir, hook_dir);
  if (!missing.empty()) {
    const std::string names = JoinNames(missing);
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip",
                  "%s needs %zu library(s) this phone does not have where the driver's namespace can see them: %s. "
                  "Put each one in %s and the driver will load.",
                  driver_lib.c_str(), missing.size(), names.c_str(), driver_dir.c_str());
    g_missing = names;
    g_missing_dir = driver_dir;
  } else {
    g_missing.clear();
    g_missing_dir.clear();
  }

  // The last argument is the out-parameter for the GPU memory-import feature, which this port does not ask
  // for; libadrenotools rejects a non-null pointer there unless that feature flag is set, so it stays null.
  void* handle = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, tmp_dir.c_str(), hook_dir.c_str(),
                                            driver_dir.c_str(), "libvulkan_freedreno.so", nullptr, nullptr);
  if (!handle) {
    g_status = "system driver (" + choice + ": the loader could not open it";
    if (!g_missing.empty())
      g_status += ", missing " + g_missing + " in " + g_missing_dir;
    else
      g_status += ", see the adrenotools lines above";
    g_status += ")";
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
    return false;
  }

  // tw2de (2026-12-16): a Vulkan ICD exports vk_icdGetInstanceProcAddr, not vkGetInstanceProcAddr, and the drivers that
  // are handed around for phones (the 18 MB vulkan.purple.so among them) export the ICD four and nothing else. Asking
  // only for vkGetInstanceProcAddr threw those drivers away with "it has no vkGetInstanceProcAddr" even when they had
  // loaded perfectly. The two symbols have the same signature and the same meaning for instance-level commands, so
  // either one is the entry, and the log says which was used.
  auto get_instance_proc_addr = reinterpret_cast<void* (*)(void*, const char*)>(::dlsym(handle, "vkGetInstanceProcAddr"));
  const char* entry_symbol = "vkGetInstanceProcAddr";
  if (!get_instance_proc_addr) {
    get_instance_proc_addr = reinterpret_cast<void* (*)(void*, const char*)>(::dlsym(handle, "vk_icdGetInstanceProcAddr"));
    entry_symbol = "vk_icdGetInstanceProcAddr";
  }
  if (!get_instance_proc_addr) {
    g_status = "system driver (" + choice + ": it exports neither vkGetInstanceProcAddr nor vk_icdGetInstanceProcAddr)";
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
    return false;
  }
  // What was actually loaded, by path, by the name the file reports for itself, and by the entry it answered on. This is
  // the line that tells the log which driver ran without anyone having to remember what was put in the folder.
  const std::string soname = ReadSoname(driver_lib);
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "loaded %s (soname \"%s\", entry %s)", driver_lib.c_str(),
                soname.empty() ? "(none)" : soname.c_str(), entry_symbol);
  g_loaded = driver_lib + " (soname \"" + (soname.empty() ? std::string("(none)") : soname) + "\", entry " +
             entry_symbol + ")";

  // 687 (686 device log, Wait run): do NOT create a probe instance here.
  // The 686 probe fetched vkCreateInstance through the adrenotools entry
  // and called it directly; that faulted at pc=0 inside the hook
  // (FAULT sig=b addr=0x0), so the bundled Turnip was rejected and the
  // boot fell back to the system driver, which lacks descriptorIndexing
  // on this phone (TW2Device MISSING A REQUIREMENT, indexing=0). The
  // picture that followed was near-black silhouettes with menu icons
  // missing, even though AO had gone grey. Before the launcher, this
  // probe never created an instance either (it fetched instance commands
  // with a null instance, got nothing, and fell through), and
  // volkInitializeCustom + the renderer's own instance creation used the
  // bundled Turnip fine (673 log: indexing found=1 enabled=1). So the
  // only pre-flight check kept is that the entry answers the global
  // vkCreateInstance query; identity is proven by the TW2Device lines
  // after the renderer creates its instance.
  if (!get_instance_proc_addr(nullptr, "vkCreateInstance")) {
    g_status = "system driver (" + choice +
               ": the custom driver opened but lacks vkCreateInstance; bundled fallback follows)";
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
    return false;
  }
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip",
                "probe: entry answers vkCreateInstance; instance creation deferred to the renderer "
                "(direct probe creation faulted in 686 and forced the system driver)");

  // volk is built with the engine; pointing it at the custom driver is what makes every later Vulkan call
  // go there instead of to /system/lib64/libvulkan.so. plume already skips its own volkInitialize() when
  // this has run, so there is exactly one initialisation.
  volkInitializeCustom(get_instance_proc_addr);

  // tw2de (2026-12-16): the status carries the path, the soname the file reports and the entry it answered on, so the
  // HUD and the boot line say which driver is in use without anyone having to remember what was put in the folder.
  {
    struct stat st {};
    const long long driver_bytes =
        ::stat(driver_lib.c_str(), &st) == 0 ? static_cast<long long>(st.st_size) : -1LL;
    g_status = choice + " driver: " + (g_loaded.empty() ? driver_lib : g_loaded) + " (" +
               std::to_string(driver_bytes) + " bytes, source " +
               (bundled_fallback ? "bundled APK" : "driver.cfg search") + ")" +
               (legacy_system ? "; migrated from legacy driver.cfg=system" : "");
  }
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "custom Vulkan driver in use: %s", g_status.c_str());
  return true;
#else
  g_status = "system driver (" + choice + ": this build has no libadrenotools)";
  Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip", "%s", g_status.c_str());
  return false;
#endif
}

}  // namespace

bool Initialize(const std::string& files_dir) {
  if (InitializeInternal(files_dir, ""))
    return true;
  const std::string choice = ReadConfig(files_dir);
  if (choice.empty() || IsReservedChoice(choice, "system") || IsReservedChoice(choice, "bundled")) {
    // InitializeInternal already tried the bundled Turnip for these choices ("system" is
    // migrated to bundled there), so reaching here means the bundled driver itself failed:
    // the system driver is the last resort and there is nothing else to fall back to.
    // Do not retry the same bundled driver a second time.
    Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip",
                  "bundled Turnip could not be used (driver.cfg said '%s'); "
                  "system driver is the last resort: %s",
                  choice.empty() ? "<none>" : choice.c_str(), g_status.c_str());
    return false;
  }
  Tw2Log::Write(ANDROID_LOG_WARN, "TW2Turnip",
                "custom driver '%s' failed to load; falling back to the bundled Turnip "
                "instead of the system driver",
                choice.c_str());
  const std::string failure_status = g_status;
  if (!InitializeInternal(files_dir, "bundled"))
    return false;
  g_status = "bundled Turnip fallback after '" + choice + "' failed (" + failure_status +
             "); now: " + g_status;
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "%s", g_status.c_str());
  return true;
}

std::string Status() { return g_status; }

std::string Probe(const std::string& files_dir) {
  const std::string dir = FindDriver(files_dir, "turnip");
  if (!dir.empty())
    return "Turnip: " + dir;
  return "no driver found (see the log for each path and its errno)";
}

}  // namespace Tw2Turnip
