# Local generation route, not ready for phone use

The generated-game APK stays internal while its delivery route is unresolved.
This alternative would distribute compiler/runtime code only, generate source
from the owner's exact XEX locally, compile it locally and load the resulting
plugin in the runtime. It is an engineering alternative, not a legal conclusion.

What is verified:
- Full patched rexcodegen library cross-compiles for Android ARM64.
- A minimal ProjectRecompiler frontend strictly links as an Android ARM64 ELF
  with /system/bin/linker64. It contains no generated game functions/assets.
- This plugin descriptor/loader decouples the runtime from generated headers.
- Synthetic host tests accept a matching descriptor, reject wrong/missing
  plugins, and refuse loading twice. No game executes in these tests.
- Generic plugin loader compiles for Android ARM64.
- Generic Android launcher strictly links without generated headers or objects.
- A host launcher with no generated game objects loads a private plugin, sets up
  its actual registry and XEX and calls the real generated body. The same
  missing-data/audio-device trap remains, not usable launch.
- ARM64 Android clang21.1.8 runs under a controlled emulator and compiles a minimal
  function, actual generated precompiled header, actual generated translation
  unit and plugin shim into AArch64 objects. The first older emulator crashed
  on standard templates; the same test passes on QEMU10, without source changes.
- The ARM64 Android linker strictly links all331 generated objects and the shim
  using official compiler builtins.330 objects in this check were cross-built,
  so this is not a complete local ARM64 rebuild.
- Compiler dependencies were relocated into APK-compatible native .so names,
  with ORIGIN-relative lookup. That relocated ARM64 compiler compiles the actual
  generated unit and relocated lld strictly links the plugin under emulation.
- LocalBuildEngine.java compiles and host tests verify exact-input rejection
  before any command, cancellation, wrong-ABI ELF rejection, path escaping and
  lossless119739 registration partitioning. No Android UI is wired yet.

What is not verified or finished:
- Phone execution of the recompiler or a local ARM64 C++ compiler.
- End-to-end app orchestration on Android, process lifetime and thermal/memory behavior.
  Java UI/coordinator/kit extraction are implemented and host-tested, not device-tested.
- Android generic launcher executing a locally built plugin, internal-storage import,
  plugin provenance and user-initiated local build flow.
- Compiler/header/runtime ABI compatibility and full strict local link.
- GPU/audio/input or gameplay with actual Disc 1 data.

Do not ask the owner to run these development files. Do not treat compilation
as successful generation on the phone. The current NDK compiler runs on Linux
x86-64, not on the phone; Termux's ARM64 compiler package is a possible bootstrap
that still needs end-to-end validation. A separate installed app plus copying
commands would be friction, not a finished phone-only experience.

plugin_shim.cpp is meant to be compiled with locally generated private source.
Its output contains game-derived code and must remain on the owner's device.
The SDK version and full build ABI must match the generic runtime. Never accept
an arbitrary internet .so as though a descriptor check made native code safe:
dlopen runs constructors before descriptor validation. Only a completed local
build workflow with established provenance may feed this interface.

Current integrated compiler prototype packaging:
- Native helpers/dependencies:254125024 bytes before APK compression.
- Generic headers/sysroot/plugin-kit ZIP:28837847 bytes, extracted163986793 bytes.
- Actual generated PCH compiles using only this pruned packaged header kit.
- Kit installer rejects traversal, duplicate entries and oversized input, and
  atomically installs only the app-bundled kit. Host tests cover traversal,
  missing required files and preservation of existing kit.
- Start requires both import-complete and local-build markers. Native loader
  independently checks the completed binary digest before dlopen.
- Native helpers use the APK native-library directory, not writable-data exec.
  Dynamic plugin remains data-private and is dlopen, not exec. Device policy
  compatibility must be tested, not inferred from these paths.
- Source/notice audit is unfinished, particularly the additional compiler
  dependency libraries. No integrated APK is approved for delivery.

The exact fixed non-game smoke test compiled, linked, loaded and returned42
under the ARM64 Android process emulator. It links official libunwind rather
than relying on API31 libc unwind exports absent in the older emulation image.
This checks the native path, not ART JNI resolution or Android app policy.

Android helper follow-up: a headless Android codegen executable strictly links
without SDL/UI shared dependencies using section elimination, not stubs.
With genuine AOSP runtime libc it maps guest memory and completes analysis
through Validate. Bounded113s emulation reaches real code emission, including
header and registration template staging, but has not completed full output.
API31+ memfd backing and app-private TMPDIR staging patches address observed
Android-helper failures. Full-generation result remains open.

A later200s active emulation bound still did not complete full generation.
Analysis completes at about45s and template staging at about96s on this host.
These are emulation timings, not phone estimates. No detached test remains.
The internal APK predates the memfd/TMPDIR fixes and must not be delivered.

Safety follow-up: launcher cancels local operations when leaving the foreground,
and blocks/cancels at Android's SEVERE thermal status. The build remains manual,
foreground-only, not an unattended overnight phone job. Cleanup asks before
removing only incomplete app-private imports/build/staging; completed plugin,
game import and installed compiler kit are preserved.14 simulated API33 tests
pass including foreground cancellation. Actual heat and app lifecycle on the
owner's phone are unverified. Compiler-only logs are available in the local log
viewer without a game import.
