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
Eleven Robolectric API33 tests pass using synthetic providers/data, including
copy and cleanup boundary refusal. Initial Arabic/English scrollable launcher
pixels were rendered using Android native graphics simulation and inspected at
393dp width. These are simulation results, not POCO/real-provider proof.
Tests and reproduction instructions are under tests/android-ui.

A process-wide operation guard prevents a newly opened Activity from starting
cleanup while a prior import thread is still stopping. Simulated regression
confirms the private partial copy stays intact in that case. Android MotionEvent
button/stick/cancel testing and native-graphics overlay rendering also pass in
Robolectric, using a captured SDL stub, not JNI or the game.

## Private packaging and last reached boundary

package_unsigned.py compiles current Java/DEX and packages exactly seven ARM64
libraries, including Xenos, with updated real-runtime notices. It checks ELF64
AArch64 ET_DYN headers, ZIP integrity, duplicate paths, required notices and
uncompressed/aligned resources.arsc when present. Output has no original XEX,
ISO or game archives, but DOES contain game-specific generated native code.
Keep it private. A diagnostic-only source bundle and its distribution notice do
not cover this build. Source/license rights review and matching source are still
required before any distribution. It is not signed, installed or game-tested.

Native launcher records only last reached boundaries in runtime-stage.txt,
shown on return to launcher: logging, exact hash, XEX loaded, suspended guest
thread created, or main thread exit. No boundary claims gameplay. Local logs
remain in app-owned files/logs. A native crash can leave the last boundary, not
an explanation or proof of execution. The first private package is about60MiB.

Touch activation waits for the native OnPostSetup callback, after the runtime's
SDL input/window attachment, rather than registering a pad on the first touch
before input initialization. The overlay drops input until that callback. The Java callback opens an explicit native joystick handle before enabling the
overlay, so Android SDL button/axis calls have a receiver before the guest
first polls. This ordering is source-checked and compiled, not device-proven.
JNI callback/player assignment still need actual native-device verification.

Touch JNI exports open/close the exact named virtual joystick and keep an
explicit handle for input. Java enables overlay only when opening succeeds,
resets axes/triggers and closes its handle before native Activity teardown.
This avoids input arriving before SDL driver opens the device. It does not
prove SDL gamepad mapping, player assignment or guest input on the phone.

## Reproduce private generated compilation

With the pinned, patched SDK and exact generated input already present:

1. Run tools/chunk_registration.py with the generated tw2_probe_register.cpp,
   project tw2_probe and a NEW private output directory. This emits60 chunks
   and dispatcher with a verified119,737-pair sequence. Keep all output private.
2. Configure this CMake target with TW2_REXSDK_DIR,
   TW2_OWNER_GENERATED_DIR, TW2_OWNER_CHUNKS_DIR and TW2_OWNER_OBJECT_DIR, plus
   NDK toolchain, ANDROID_ABI=arm64-v8a, ANDROID_PLATFORM=android-31,
   CMAKE_BUILD_TYPE=Release and REXGLUE_ENABLE_TRACY=OFF. Objects need not exist
   at configure time. Chunk filenames are derived from their source directory.
3. Run compile_generated.py with --ndk, --generated, --chunks, --output and
   --flags-make pointing at CMakeFiles/tw2_owner_main.dir/flags.make. Repeat
   bounded batches until all331 objects are current. It uses-O0 intentionally.
   PCH creation is atomic and its dependency file covers SDK/generated headers;
   compiler/flags/script changes invalidate it. A fresh full331-object rebuild with the reusable helper now passes,
   using chunk sources independently regenerated by the reusable splitter.
   All119,737 registration pairs/order match the prior set. Strict launcher
   link with these fresh objects also passes. No game was executed.
4. Build tw2_owner_main with CMake, then audit native dependency closure before
   private packaging. No game or generated source belongs in the repository.

make_source_bundle.py builds a private SDK/component-source archive from the
current patched SDK, initialized submodule source and port integration source.
It excludes original/generated game data, build artifacts, credentials and
upstream prebuilt tool/test executables. A per-file hash manifest records every
included file. The recorded bundle02 has19,247 verified source entries, no ELF
or PE payloads and no duplicate paths. This is component source, not a standalone
rebuild of the generated game library or a grant of distribution rights.

## Imported SDK services are not all implemented

A source audit finds223 distinct direct imported service names in generated C++.
Sixteen resolve to explicit SDK stub exports. Kernel I/O/object/share-access,
network, mic/device and some UI/stat routines are among them. Zero unsupported
instruction markers in generated C++ does not make these services complete.
No runtime evidence yet establishes which stub paths execute or block startup.
Do not patch these by returning invented success. audit_import_stubs.py reports
symbol names/counts without copying generated game source, with a synthetic test.
An ordinary function export may also be partial; this is not a full HLE audit.

A separate installed Linux-host SDK tool-mode harness returned setup=0 and
LoadXexImage=0 for the exact input, followed by Shutdown. No generated game code
was linked and no module/guest thread/GPU was started. This narrows host loader
uncertainty only, not Android/phone loading or game execution. Harness and
hash-bound wrapper are under host-validation; original XEX remains private.

Host validation progressed beyond load-only: private generated host objects linked,
exact registry setup0/load0 and entry registration passed. A separate network-
blocked8s probe entered the real generated xstart body and made game data file
requests, then failed with absent data/null-like accesses and missing indirect
function0x82D7D668. No graphics/gameplay or Android execution is established.
That target is now identified from this exact input's runtime failure, not a
foreign profile. Isolated regeneration including it succeeds. A bounded host observing wrapper
confirms the emitted function is called once, and the prior missing-target abort
does not recur before the planned8s stop. Null-like guest faults remain. The
new registry has119,738 pairs. All331 Android generated objects and four
launcher objects were separately rebuilt and strictly linked, not run on Android.
The old unsigned APK is retained unchanged.
See host-validation for the bounded probe and limitations. Missing full game
data means this host probe cannot establish a usable launch.

Recreate the exact-input manifest with tools/owner_codegen_manifest.py --xex
pointing at the private exact executable and --manifest at a new private file.
It hash-checks the input, loads the15 direct-branch hints and two runtime-observed
callbacks from separate evidence records, rejects duplicate/misaligned/foreign
hints and refuses to overwrite a file. It does not run codegen or guest code.

The follow-up audio-backed host probe exposes a second callback/thunk at
0x82D7D648, now actually invoked after full regeneration. Its inclusion is
Android-compiled/linked, not device-tested. See host-validation for the remaining
debug trap, missing-data and host-device limits. The Android launcher now records
actual generated xstart entry through a wrapper that calls the real body, without
claiming rendering/gameplay. A local-only log viewer displays the last16KiB of
the newest runtime log, ignores non-log files and does not upload anything.
Thirteen API33 simulated tests pass; updated launcher pixels were inspected.

Preflight also rejects an XEX-only selection or an empty/missing data directory
before staging/copy. This is a folder-shape check, not proof of every packed
asset or complete Disc 1 data. Originals remain untouched.
