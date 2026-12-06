# Renut path: the 104 undefined symbols at link, mapped to sources

Measured, not estimated: `ld.lld` output of the `TW2_WITH_RENUT=ON` arm64 link at
commit `3035fce` (saved as `/tmp/link10.err` on the build machine, 22:37 local).
104 undefined symbols, 104 unique. The groups below name the translation unit
that defines each symbol, found by scanning the vendored trees.

Target state: only the 37 `__imp__sub_*` symbols stay undefined, because those
are the generated game functions and no local build can produce them.

The groups add up: 37 + 33 + 8 + 4 + 15 + 6 + 1 = 104.

## 1. Generated game code: 37

`__imp__sub_*` (37 distinct addresses, 0x82896880 through 0x82D2C598). Emitted by
`rexglue codegen` in CI. Nothing to fix locally.

## 2. Not compiled, source is vendored: 33

Add to the build; every one of these files is already in the tree.

| symbols | source |
| --- | --- |
| `renut::frame_stats::OnGameFrame`, `OnGameThreadWait`, `OnGpuFrame`, `OnRenderThreadFrame`, `TakeGameThreadWaitMs` (5) | `renut_engine/perf/frame_stats.cpp` (globbed nowhere: the recursive globs cover `gpu/`, `cpu/` and the top level only) |
| `renut::gpu::Fsr1RcasRunLocked` (1) | `renut_engine/gpu/render/fsr1.cpp` (excluded) |
| `renut::gpu::Fsr3DiagFlags`, `Fsr3FrameStartLocked`, `Fsr3JitterNdc`, `Fsr3On` (4) | `renut_engine/gpu/render/fsr3.cpp` (excluded) |
| `renut::gpu::compile_notice::*` (5) | `renut_engine/gpu/backend/compile_notice.cpp` (excluded) |
| `renut::gpu::achievement_popup::*` (3) | `renut_engine/gpu/backend/achievement_popup.cpp` (excluded) |
| `renut::nxs::LoadPiece`, `ScanFileRange`, `ScanPiece` (3) | `renut_engine/gpu/nx_shaders/shader_scan.cpp` (excluded) |
| `tw2de::EnhancementActive`, `CodegenChecksReport` (2) | `renut_engine/cpu/tw2de_enhancements.cpp` |
| `tw2de::GlyphsActive`, `GlyphsPatchAtlas` (2) | `renut_engine/cpu/tw2de_glyphs.cpp` |
| `tw2de::ImagesActive`, `ImagesPatch` (2) | `renut_engine/cpu/tw2de_images.cpp` |
| `tw2de::SwitchButtonsActive`, `SwitchButtonsPatch` (2) | `renut_engine/cpu/tw2de_switch_buttons.cpp` (excluded) |
| `tw2de::TextureSourcesNoteUpload`, `TextureSourcesOn` (2) | `renut_engine/cpu/tw2de_texture_sources.cpp` |
| `tw2de::RenderHeight` (1) | `renut_engine/cpu/tw2de_render_resolution.cpp` |
| `tw2de::profiler::FrameBoundary` (1) | `renut_engine/profiler/profiler.cpp` (globbed nowhere) |

The `cpu/` files are globbed, so the ones listed as globbed-and-still-undefined
either failed to compile in the last full build or were added after the link
log; a rebuild settles which. The five excluded files have to compile before
they can be added: `fsr1`/`fsr3` need their shader blobs, `compile_notice` and
`achievement_popup` include Switch-only generated blobs, and `shader_scan.cpp`
includes `switch.h`.

Rebuilt since: the `tw2de::*` rows were a stale-object artifact. Those symbols
are defined in the `cpu/` files above, and the real cause of both the earlier
"undefined" and the later "duplicate symbol" link was
`renut_engine/cpu/tw2de_tw2_stubs.cpp`, tw2de's own stand-in for the FF-only
sources written while they were out of the build. It duplicates `RenderHeight`,
`TextsInit`, `FnxfXiiiLrLoadFadeHold` and the render cvars, so it is now
excluded and the real files win.

## 3. Third-party implementations not vendored: 8

| symbols | missing file |
| --- | --- |
| `o1heapAllocate`, `o1heapFree`, `o1heapGetDiagnostics`, `o1heapInit` (4) | `o1heap.c` (only `include/o1heap/o1heap.h` is vendored) |
| `smolv::Decode`, `smolv::Encode`, `smolv::GetDecodedBufferSize` (3) | `smolv.cpp` (only `include/smolv/smolv.h` is vendored) |
| `fmt::v12::vprintln` (1) | fmt 12.1.0's `src/format.cc`; only the headers are vendored, so the non-inline `vprintln` has no definition |

## 4. Android compat, no source anywhere: 4

| symbols | why |
| --- | --- |
| `getcontext`, `makecontext`, `swapcontext` (3) | bionic declares them, does not implement them. The SDK's fibers (`core/fiber_posix.cpp`) call them. Needs an aarch64 implementation. |
| `pthread_cond_clockwait` (1) | API 30+; the port's `minSdkVersion` is 29. Needs a shim over `pthread_cond_timedwait` with the clock converted. |

## 5. tw2de app-level glue, not vendored: 15

`FLAGS_tw2de_background_compile_core_storage_`, `FLAGS_tw2de_gpu_blend_skip_storage_`,
`FLAGS_tw2de_gpu_bool_spec_storage_`, `FLAGS_tw2de_gpu_robustness_off_storage_`,
`FLAGS_tw2de_gpu_tess_grid_storage_`, `FLAGS_tw2de_scene_height_storage_`,
`FLAGS_tw2de_scene_width_storage_` (7), `FnxfXiiiLrDumpThreadStacks`,
`FnxfXiiiLrLoadFadeHold`, `RexStallDumpNote`, `g_tw2de_store_cards`,
`g_xrGlslHeader`, `g_xrGlslHeaderSize` (the GLSL blob `xenos_glsl.cpp` expects),
plus `rex::system::XObject::Release` and `rex::system::kernel_state`, which the SDK
runtime archive does not export. The tw2de ones live in tw2de's own app sources
(`tw2nx/app/src/tw2de_stall_dump.cpp`, `tw2de_slot_wait_diag.cpp`,
`tw2de_renderer_shared.cpp`), none of which this port vendors. Stubs with the
console features off are the honest fit: the port runs at low settings and none of
these are on that path.

## 6. Allocator wrap pairs: 6

`__real___malloc_lock`, `__real__calloc_r`, `__real__free_r`, `__real__malloc_r`,
`__real__memalign_r`, `__real__realloc_r` — the SDK's `thread_alloc.cpp` is
written for glibc's `-Wl,--wrap` scheme, whose `__real_*` counterparts do not
exist in bionic. The wrap flags are currently passed in `CMakeLists.txt`; dropping
them leaves the SDK's `__wrap_*` functions unreferenced and removes all six
symbols. Replacing them with hand-written `__real_*` functions would recurse: the
call inside such a function is itself wrapped.

## 7. One SDK API: 1

`rex::filesystem::OpenAndroidContentFileDescriptor(string_view, char const*)`,
declared by `renut_thirdparty/include/tw2desdk/rex/filesystem.h`. The SDK runtime
archive predates the Android content-file path, so this needs a definition: an
`AAssetManager`-backed open, or a stub that fails and lets the VFS fall back to
the files the port already mounts.
