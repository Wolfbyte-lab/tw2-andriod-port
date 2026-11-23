# Android native build and input-profile checkpoint

## Verified native build

On 23 November 2026 the custom native target cross-compiled and linked with:

- Android NDK r30, Clang 21.0.0
- CMake 3.31
- arm64-v8a, API 29, Release
- No generated guest source files

The output was an AArch64 ELF shared library with the expected JNI exports.
The `TW2_LookupRecompiledFunc` and registry symbols were still weak/absent.
This is a loader/runtime-shell build, not a game build. No APK or device execution
was verified. The repository workflow uses NDK r26d; this result does not validate
that different toolchain or its packaging steps.

```sh
cmake -S . -B build-android \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-android -j2
```

Official NDK source: https://developer.android.com/ndk/downloads

## Exact input profile, analysis only

The identified owner input is SHA-256
`7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0`.
The official ReXGlue 0.10.0 host tool independently read Title ID `57520824`,
Media ID `45F19158`, version `0.0.0.4` and timestamp `2012-02-26 21:40:30 UTC`.
No upstream version's function map was supplied.

The map-free analysis passed Register and Scan and reached Discover in a bounded
110-second run with logging disabled. It did not complete code generation within
that run. An earlier verbose run reached only Register. A timeout is a limit on
this experiment, not proof that analysis cannot complete or that the game cannot
be ported. Restarting bounded runs throws away discovery work.

Use one uninterrupted run on a host that permits its required runtime. Keep the
output private because emitted C++ may contain translated game content:

```sh
python3 tools/probe_xex_profile.py \
  --rexglue /absolute/path/to/rexglue \
  --xex /absolute/path/to/default.xex \
  --output /private/new-probe-directory --timeout 1800
```

The probe checks the exact input and tool version, writes a fresh manifest without
foreign maps, and records completion versus timeout in `summary.json`. It never
executes guest code or declares a runtime profile validated. A new empty output
directory avoids treating stale files as a new successful run.

On Ubuntu 22.04 the official Linux binary initially required a newer libstdc++
(GLIBCXX_3.4.31 and GLIBCXX_3.4.32). An isolated GCC 13 runtime library on
`LD_LIBRARY_PATH` let its version and analysis commands run; no system library was
replaced. This is a host requirement, not an Android dependency.

Official tool release:
https://github.com/rexglue/rexglue-sdk/releases/tag/v0.10.0

## Next proof required

1. Complete map-free discovery/codegen for the identified input without changing
   the production supported-input gate.
2. Audit unresolved branches, imports, exceptions and indirect targets. Port
   Witcher-specific hooks only after their addresses/signatures are validated.
3. Select one Android-capable SDK revision and keep its generated ABI, context,
   runtime and graphics plugin together. The custom `PPCContext*` dispatch is not
   interchangeable with upstream generated `PPCContext&` calls.
4. Cross-compile the matched runtime and actual generated guest sources, package,
   then test on the owner's device. A background Vulkan clear or a counter is not
   game rendering.

Reference implementation sources, not proof of this game's Android behavior:
https://github.com/v1ab1/witcher2nx
https://github.com/hardsilinder/FableDroid
