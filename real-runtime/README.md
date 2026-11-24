# Exact-input real-runtime build checkpoint

24 November 2026: exact-image codegen completed locally. All 269 generated game
partitions and init.cpp compiled with Android NDK r30, ARM64 API31, C++23, -O0.
The original registration unit exceeded a bounded55s compile. Splitting its
119,737 calls into60 chunks plus dispatcher compiled successfully. A sequence
audit verified every address/function pair and its order against the original.
The reusable tool is tools/chunk_registration.py with three synthetic tests.

Strict shared-library link with --no-undefined succeeded across331 objects.
ELF is AArch64 DYN, exports xstart, PPCImageConfig and registration. Dynamic
closure check finds no missing strong symbols across real runtime, SDL3,
mspack, FFmpeg and Android API31 platform stubs. Relink uses static libc++ to
match the pinned runtime, avoiding an extra libc++_shared dependency. Unoptimized
library is about199MiB and stays private/local, never committed here.

This does not establish runtime image loading, hooks, GPU success, gameplay,
performance, or an installable game. The diagnostic0.3 phone result establishes
only native loading, synthetic ABI call and tool-mode setup. No game assets or
generated game code are part of this repository checkpoint.

## Next integration gate

Use a separate real-runtime target. Do not mix the custom interpreter's context,
HLE or dispatcher into real SDK code. Runtime::Setup(PPCImageConfig, config)
initializes the exact-image function table from PPCFuncMappings. Code generation
contains entrypoint xstart at0x82880808, but execution still needs a version/hash
guard and a runtime-owned XEX loading path. Never silently enable the older root
codegen production gate or transplant foreign fixed-address hooks.

ReXApp's SDL Android lifecycle already initializes platform memory, threading and
filesystem, then presentation, runtime, XEX load and module launch. A game app
must provide legitimate user-selected local game data, save/cache paths, the
Xenos plugin, input/audio and surface lifecycle. Android scoped-storage access
needs a safe picker/copy flow rather than assuming another app's private folder
is readable. No account sign-in, security toggle or private game upload is needed.

## Launcher prototype, not ready for device delivery

main.cpp compiles and strictly links with generated code, SDL entrypoint and
ReXApp. It requires the exact SHA256 before runtime construction/XEX load and
selects Xenos without a silent fallback. Uses app-owned game/saves/cache paths.
The Java prototype compiles with all twelve SDL classes and Android35 API jar;
manifest links with aapt2 and requests no network/broad-storage permissions.

User-selected SAF tree import copies original files locally, rejects path
traversal/reserved marker collisions, checks disk space during copy, verifies
XEX digest before rename and never overwrites an existing game folder. This
prototype still needs lifecycle-safe background import, cancel/recovery cleanup,
folder-size/storage preflight, an Arabic/readable progress UI, source/license
pair packaging and actual visual inspection before any new APK delivery. A
failed import remains private rather than deleting anything automatically.
Current copy runs in an Activity-owned thread and is not rotation/process-death
safe. Do not ask the user to import many GB with this unfinished flow.

No touch controls are provided yet; SDL handles physical controllers only.
No APK or full game has been tested from this prototype.

Later prototype work adds cancel checks, folder-size preflight with256MiB reserve,
rotation config handling and cancellation on Activity destruction. Failed imports
still need explicit recovery/removal UI. None of this has had pixel or device
validation. Native launcher main, SDK SDL entrypoint, ReXApp and SHA256 compile
and link strictly against all generated code and real runtime. Do not package or
deliver until import recovery and visual checks are complete.

Clean generation repeat without discarded owner fallback or malloc instrumentation
completed exit0 in25.66 seconds, peak490,912KiB, with zero rewritten outputs.
A synthetic ldbrx fixture emits64-bit reversed load and RA=0 semantics correctly.
