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
