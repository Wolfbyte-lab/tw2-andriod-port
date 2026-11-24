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

The existing game app remains unchanged. A separate Java harness is now under
`android/`, using application ID `com.port.witcher2.diagnostic`. Neither native
method has been called on the owner's phone. Do not report the returned success strings as observed results.
This is compile/link evidence only. A future APK must package the diagnostic,
runtime and SDL3 libraries with their license notices and test loading, lifecycle
and cleanup on Android before it can supply device evidence.

The production game path still requires completed exact-version codegen, validated
hooks, graphics setup and a separate real-runtime app lifecycle. Passing this
small synthetic check would not establish any of those.

## Unsigned packaging

`package_unsigned.py` takes explicit JDK, Android platform/build-tools and built
library paths, compiles the Java harness and packages only its DEX and three
native libraries. It requires a new output directory, so stale files cannot be
mistaken for fresh results. The result is unsigned and not ready for installation.
Third-party notices/source obligations, secure signing, package inspection and
visual/device testing remain separate requirements. Never include a signing key,
password or game asset in this source tree.

The independent harness requests no Android permissions and has no networking or
game-file picker. Its only action is the diagnostic. Tool-mode setup may reserve a
large virtual address range and can still fail or crash on a device; this needs
real device testing. A Java catch cannot recover a native process crash.

## Replaceable LGPL components

For the diagnostic distribution, apply `lgpl-shared.patch` after the pinned Android
patch. This builds libmspack, libavutil and libavcodec as separate shared libraries.
It exposes the FFmpeg API while binding its internal ARM64 assembly references
locally, and supplies the missing ARM64 IDCT initialization unit. This variant
cross-builds successfully; ELF DT_NEEDED entries confirm replacement boundaries.
It has not been device-tested or audio-tested.

The unsigned packager now includes those three extra libraries and the bundled
`notices/` texts. Corresponding source and build scripts must accompany any binary
distribution. The source tree permits rebuilding/replacing these libraries and
repackaging the APK with the recipient's own signing key. No signature check or
restriction on library replacement is implemented by this app. Do not prevent
reverse engineering for debugging modifications to LGPL components.

## Device checkpoint, 24 November 2026

The owner supplied a phone screenshot after diagnostic 0.3. It shows the
context/reference ABI check passed and real-runtime tool-mode setup passed.
The UI is readable and Run checks is disabled after completion. This establishes
installation, native loading, the synthetic host call and tool-mode setup on the
reported POCO X3 Pro / Android 13. No XEX was loaded and no game executed.
There is no GPU or gameplay evidence. Private screenshot is not stored here.

0.2 had a final repacking defect: resources.arsc was compressed. 0.3 keeps the
resource table uncompressed and 4-byte aligned. verify_apk.py rejects the faulty
0.2 and passes signed 0.3. Debug stripping now occurs before native packaging.
