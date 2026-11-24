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
  function into an AArch64 object. A standard-library template test crashes in
  that emulated setup. This is unresolved and is not phone evidence.

What is not verified or finished:
- Phone execution of the recompiler or a local ARM64 C++ compiler.
- App UI/JNI orchestration, progress/cancellation and thermal/memory behavior.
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
