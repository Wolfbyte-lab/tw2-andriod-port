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
prototype still needs robust process-death handling, Android provider tests,
an Arabic/readable progress UI, source/license
pair packaging and actual visual inspection before any new APK delivery. A
failed import remains private rather than deleting anything automatically.
Current copy runs in an Activity-owned thread and is not rotation/process-death
safe. Do not ask the user to import many GB with this unfinished flow.

Touch support is an unverified source prototype, detailed below.
No APK or full game has been tested from this prototype.

Later prototype work adds cancel checks, folder-size preflight with256MiB reserve,
rotation config handling and cancellation on Activity destruction. Failed imports
have explicit private-copy recovery UI. None of this has had pixel or device
validation. Native launcher main, SDK SDL entrypoint, ReXApp and SHA256 compile
and link strictly against all generated code and real runtime. Do not package or
deliver until import recovery and visual checks are complete.

Clean generation repeat without discarded owner fallback or malloc instrumentation
completed exit0 in25.66 seconds, peak490,912KiB, with zero rewritten outputs.
A synthetic ldbrx fixture emits64-bit reversed load and RA=0 semantics correctly.

Import prototype now has explicit user-confirmed deletion limited to the
incomplete private copy, periodic progress, cancellation, keep-screen-on during
copy, folder-size preflight, and on-destroy cancellation. It still requires
Android provider/lifecycle tests and actual pixels; successful javac is not
proof that import works on the owner's phone. Do not call it ready.

compile_generated.py provides bounded incremental331-source compilation with
matching configured SDK include/define flags, PCH and atomic per-object outputs.
The full object set used for the recorded link was compiled in bounded batches
with equivalent explicit flags. It is not shipped as a generated binary here.

Touch prototype now compiles: overlay supplies two sticks, face buttons,
shoulders/triggers, d-pad, Start/Back and stick clicks through SDL virtual pad.
Pointer ownership prevents two fingers from fighting one control; pause/cancel
releases held state. A Java stub test checks single registration, axis clamping,
neutral triggers and reset. Neither native SDL virtual-device assignment nor
actual on-phone multitouch/geometry has been verified. Earlier statement that
no touch controls exist is superseded only at source-prototype level, not as a
ready feature. Host rendering of the actual onDraw code was inspected at2400x1080 and1920x1080.
This is a geometry preview using Java2D stubs, not Android or device validation.
The importer still has no Android pixel/provider validation; no APK is ready.

Further import safety: exact source XEX is checked before staging-directory
creation or large copy, then the local copy is checked again before completion.
Hash reads and size traversal are cancellable. Pure-Java import tests cover
hash fixture, unsafe filenames, null streams, interruption and read failure.
Ten Robolectric API33 tests pass using synthetic providers/data, including
copy and cleanup boundary refusal. Initial Arabic/English scrollable launcher
pixels were rendered using Android native graphics simulation and inspected at
393dp width. These are simulation results, not POCO/real-provider proof.
Tests and reproduction instructions are under tests/android-ui.

A process-wide operation guard prevents a newly opened Activity from starting
cleanup while a prior import thread is still stopping. Simulated regression
confirms the private partial copy stays intact in that case. Android MotionEvent
button/stick/cancel testing and native-graphics overlay rendering also pass in
Robolectric, using a captured SDL stub, not JNI or the game.
