# The Witcher 2 — native Android port

The Xbox 360 version of The Witcher 2, recompiled to run natively on Android.

This is not an emulator. The game's PowerPC code is translated to ARM64 ahead of time by a static recompiler, so the phone executes compiled game code instead of interpreting instructions at runtime.

Developed by a solo developer, from a phone.

## By the numbers

- **~119,700** functions from the Xbox 360 executable recompiled into C++, across 546 generated files.
- **343** renderer hooks intercepting the game's own D3D device path.
- **0** unresolved branches and **0** unresolved calls in the generated code.
- Real game code executing on a phone, with no emulator in the loop.

## Status

**Not finished and not yet properly playable.** Menus render fast and
flicker-free, the New Game opening plays, and gameplay is upright with
correct colour — but movement still stutters and checkerboard/blur
glitches remain, and sound is not yet working reliably in gameplay.

Working today:

- The game executable loads, reads its own data, and recompiled code runs.
- Its own D3D device path is hooked into the Vulkan renderer and presents.
- Menus and the opening scene render; gameplay (Geralt, world, HUD) is upright.

Not working yet:

- Smooth Geralt movement (stutter / duplicate-frame delivery).
- Checkerboard and blur/haze artefacts in gameplay.
- Reliable gameplay audio.

## Why this is hard

The Xbox 360 build of this game exists as a single PowerPC executable and a folder of packed data files. There is no source, no symbols and no reference implementation. Every system call, every structure layout and every GPU command the game expects has to be reconstructed by reading the game's own machine code, and the only way to find out that you got one wrong is to run it and watch where it stops.

Getting a retail game to execute a frame on a phone this way is a long chain of exact details, each one silent when wrong.

## How it fits together

- **Static recompilation** — `default.xex` is analysed and its PowerPC code is emitted as C++ (`generated_src`), then compiled to ARM64.
- **Runtime** — ReXGlue, an Android-compatible Xbox 360 runtime layer, provides the system calls the game expects.
- **Renderer** — renut, a native Vulkan renderer, replaces emulated Xenos GPU. The game's own D3D device path is intercepted and routed into it.
- **App** — a small Android app mounts your game folder, starts the runtime, and shows the log.

## Requirements

- An ARM64 Android device with a Vulkan-capable GPU. Developed against a POCO X3 Pro (Snapdragon 860 / Adreno 640, 8 GB RAM).
- Your own copy of The Witcher 2 for Xbox 360. No game data is included in this repository.

## Building

Builds run on GitHub Actions — see `.github/workflows/`. The pipeline downloads the runtime SDK, generates the recompiled game code, compiles it for ARM64, links the app and produces an APK.

For a local build you need the Android NDK and the ReXGlue SDK; the workflow is the reference for exact steps and versions.

## What this is not

- Not an emulator, and not a wrapper around one.
- Not a PC port.
- Not finished.

## Related work

- ReXGlue — the runtime this is built on.
- The Android Metal Gear Rising port, which proved this approach works on this class of hardware.
