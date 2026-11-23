# Matched Android runtime build experiment

This is a separate runtime experiment. It does not replace the custom runtime in
the root CMake target and does not claim that Witcher 2 runs on Android.

On 23 November 2026 these real SDK targets cross-compiled and linked successfully:

- `rexruntime` -> `librexruntime.so`
- `rexgpu-xenos` -> `librexgpu-xenos.so`

Both outputs were inspected as AArch64 ELF shared libraries. The graphics plugin
needs the runtime and SDL3; the runtime needs SDL3 and Android system libraries.
Neither library contains the Witcher 2 recompiled function map. No APK, Android
loader test, game rendering or performance was verified.

## Exact source set

- SDK repository: https://github.com/himdo/rexglue-sdk
- SDK revision: `cc5f03dd0488720a0f277412d7c36b63964d5b18`
- Android patch source: https://github.com/hardsilinder/FableDroid
- FableDroid revision: `313fc9f759e804ecd7d8bf2a5574cd65555765b8`
- Patch: `thirdparty/rexglue-sdk-android.patch`
- Patch SHA-256: `a0ed02b6c02a53a1fb43a64082ccb64619290d188dc31ffd954d530b8af24a21`

The SDK revision is FableDroid's recorded gitlink, not a floating branch tip.
Only its Android patch was applied in this experiment. Other FableDroid patches
were not implicitly copied. External code remains under its original licenses;
review them before redistributing or incorporating it into the product.

## Reproduce in separate source/build directories

Requirements: Git, CMake 3.31, Android NDK r30, host build tools. The experiment
used API 31 for this SDK path. The existing custom shell was separately built for
API 29. Raising the final app's minimum API is a later product decision.

```sh
git clone --filter=blob:none --no-checkout https://github.com/himdo/rexglue-sdk.git rex-android-sdk
git -C rex-android-sdk checkout cc5f03dd0488720a0f277412d7c36b63964d5b18

git clone --filter=blob:none --no-checkout https://github.com/hardsilinder/FableDroid.git fabledroid-reference
git -C fabledroid-reference checkout 313fc9f759e804ecd7d8bf2a5574cd65555765b8
sha256sum fabledroid-reference/thirdparty/rexglue-sdk-android.patch
git -C rex-android-sdk apply --check ../fabledroid-reference/thirdparty/rexglue-sdk-android.patch
git -C rex-android-sdk apply ../fabledroid-reference/thirdparty/rexglue-sdk-android.patch

git -C rex-android-sdk submodule update --init --depth 1 \
  thirdparty/libmspack thirdparty/glslang thirdparty/FFmpeg \
  thirdparty/tomlplusplus thirdparty/simde thirdparty/xxHash \
  thirdparty/spdlog thirdparty/fmt thirdparty/utfcpp \
  thirdparty/vulkan-headers thirdparty/vulkan-loader \
  thirdparty/vulkan-memory-allocator thirdparty/imgui \
  thirdparty/spirv-tools thirdparty/spirv-headers thirdparty/cli11 \
  thirdparty/o1heap thirdparty/sdl3 thirdparty/inja thirdparty/tracy

cmake -S rex-android-sdk -B rex-android-build \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-31 \
  -DCMAKE_BUILD_TYPE=Release -DREXGLUE_ENABLE_TRACY=OFF
cmake --build rex-android-build --target rexruntime -j2
cmake --build rex-android-build --target rexgpu-xenos -j2
```

Use the submodule commits in the selected SDK tree. Do not update them to current
branch tips. The SDK's output directory is named `out/linux-arm64` even in this
Android cross-build; its name alone does not prove the ABI. Inspect the actual ELF
with the NDK's `llvm-readelf` and verify the Android dependencies.

An interrupted native build can resume in the same build directory, reusing
completed objects. The map-free codegen probe currently has no verified resumable
discovery checkpoint, so restarting it discards analysis progress.

## Integration boundary

Do not cast between the custom project's `PPCContext` and the real SDK's context.
Do not link the custom HLE and real kernel as if they were one implementation.
The future real-runtime app needs its own target and generated image configuration,
a validated version-specific function registry, Android surface/input lifecycle
and an explicit game-data path. Keep the old target as a rollback until the real
path builds and passes device tests. A graphics plugin that links is necessary
work, not proof that the phone's Vulkan features or game-specific draws work.
