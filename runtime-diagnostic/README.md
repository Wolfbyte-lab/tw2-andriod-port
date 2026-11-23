# Real-runtime Android integration diagnostic

Separate from the root custom-interpreter target. This target uses only the real
SDK's `PPCContext&` ABI, runtime and dispatcher. It deliberately does not include
`src/ppc_runtime.h`, custom HLE, game address maps, game code or any module-launch
call. It does not modify the existing launcher.

Use the exact prepared SDK from `docs/android-runtime-build.md`:

```sh
cmake -S runtime-diagnostic -B build-runtime-diagnostic \
  -DTW2_REXSDK_DIR=/absolute/path/to/rex-android-sdk \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-31 \
  -DCMAKE_BUILD_TYPE=Release -DREXGLUE_ENABLE_TRACY=OFF
cmake --build build-runtime-diagnostic --target tw2_rex_diagnostic -j2
```

Verified on 23 November 2026: this target compiles and links with NDK r30 and the
pinned patched SDK. `libtw2_rex_diagnostic.so` is an AArch64 shared library. Its
runtime methods resolve through `librexruntime.so`, not the custom interpreter.
The build emitted an SDK inline-assembly width warning in `fpscr.h`; it was not a
build failure and has not been validated on a device.

Two JNI methods are ready for a future harness class
`com.port.witcher2.RuntimeDiagnostic`:

- `static native String nativeAbiCheck()`: invokes a synthetic host function using
  the real SDK context/reference signature. It does not access game memory.
- `static native String nativeToolModeCheck(String gameRoot, String userRoot)`:
  sets up and shuts down a tool-mode runtime without loading any XEX or launching
  a module. Use app-owned private paths and call off the UI thread. It may create
  runtime/VFS state under those paths. Do not call concurrently with another
  runtime setup or with a running game.

The current Java app has no such class, so neither method has been called on the
owner's phone. Do not report the returned success strings as observed results.
This is compile/link evidence only. A future APK must package the diagnostic,
runtime and SDL3 libraries with their license notices and test loading, lifecycle
and cleanup on Android before it can supply device evidence.

The production game path still requires completed exact-version codegen, validated
hooks, graphics setup and a separate real-runtime app lifecycle. Passing this
small synthetic check would not establish any of those.
