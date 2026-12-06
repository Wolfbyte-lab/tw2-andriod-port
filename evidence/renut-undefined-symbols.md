# Renut path: undefined symbols at the arm64 link, before and after the fix pass

Measured, not estimated. The numbers below come from `ld.lld` on the
`TW2_WITH_RENUT=ON` arm64 build (`make -C /tmp/cfg2 witcher2_port -j1`, NDK r30,
android-29) with `-Wl,--error-limit=0`.

## Correction about the earlier numbers

Two earlier statements in this file and in my reports were wrong and are
replaced here:

1. "0 host-side undefined" was wrong. `ld.lld` stops at 20 errors by default, so
   the run that showed 20 `__imp__sub_*` lines was showing the first 20 of 198.
   The host-side list was never empty.
2. The first pass claimed the wrap flags could simply be dropped to remove the
   six `__real_*` symbols. Dropping the flags did remove the wrap behaviour, but
   the SDK archive objects that implement the hooks are still pulled in and still
   reference `__real_malloc` and friends. There are now eleven of them, not six.

## Where it stands at commit `abb3a06` (uncapped link)

| | count |
| --- | --- |
| total undefined-symbol errors | 176 |
| unique `__imp__sub_*` guest entry points | 176 |
| unique host-side symbols | 0 |
| duplicate symbols | 0 |

Measured by running the link step from `CMakeFiles/witcher2_port.dir/link.txt`
directly (same command make runs) with `-Wl,--error-limit=0`, after rebuilding the
two translation units the second pass changed. The `.so` is not produced: the 176
guest entry points are the only thing missing, and only codegen supplies them.

Before the second pass, the same link at `edaf688` reported 198 undefined: 179
`__imp__sub_*` and 19 host-side. The three that left with the exclusion of
`cpu/tw2de_mover_diag.cpp` are the three `__imp__` addresses that file was the
only referencer of.

At commit `3035fce` the link reported 104 undefined symbols. The
translation-unit mapping below is what that first pass used; the sections marked
closed are kept as the record of what each group was and how it was fixed.

## 1. Generated game code: 176 (open, by design)

`__imp__sub_*`. These are recompiled guest functions whose address the engine
takes; `rexglue codegen` emits them. Verified in the v0.10.1 source that codegen
is what produces the `__imp__` form (`src/codegen/builders/context.cpp:250,255,306`,
`src/codegen/phase_register.cpp:480`). `generated_src/` is a build artifact and is
not in the tree, which is why a local link always ends here. Nothing to fix
locally; the CI run recompiles `game_bin/default.xex` before it links.

## 2. Allocator and mutex hooks: 11 (closed at `abb3a06`)

`__real_malloc`, `__real_calloc`, `__real_realloc`, `__real_free`,
`__real_pthread_mutex_lock`, `__real___malloc_lock`, `__real__calloc_r`,
`__real__free_r`, `__real__malloc_r`, `__real__memalign_r`, `__real__realloc_r`.

The SDK's `thread_alloc.cpp` is written for glibc's `-Wl,--wrap` scheme: its
`__wrap_*` functions call the `__real_*` counterparts. Bionic has no such
symbols. The wrap flags are gone from `CMakeLists.txt` (commit `d08f987`), which
is correct, but the objects still reference `__real_*`.

Fixed: `src/renut_android_compat.cpp` defines all eleven as forwarders to the libc
entry points, with the signatures copied from `thread_alloc.cpp`'s own `extern "C"`
block (lines 30-37 and 737-741). With no wrap flags in play nothing renames
`malloc` back onto the forwarder, so there is no recursion. `__real___malloc_lock`
is a no-op because bionic's allocator locks internally.

## 3. zlib: 4 (closed at `abb3a06`)

`inflate`, `inflateInit2_`, `inflateEnd`, `zlibVersion`, referenced from
`renut_engine/cpu/tw2de_native_zlib.cpp` (guest `sub_82C93B98`). The NDK sysroot
ships `libz.so`; the target just does not link it.

Fixed: `z` added to the target's link libraries. The NDK sysroot ships `libz.so` for android-29.

## 4. tw2de app-level glue, still not vendored: 4 (closed at `abb3a06`)

| symbols | why |
| --- | --- |
| `FnxfXiiiLrBudgetedWalk` (1) | tw2de's own app source, same family as `FnxfXiiiLrDumpThreadStacks`, which is already stubbed |
| `tw2de::CodegenChecksReport(int)` (1) | `renut_engine/cpu/tw2de_enhancements.cpp` is in the tree but its diagnostics path needs tw2de app code |
| `tw2de::SwitchButtonsActive`, `tw2de::SwitchButtonsPatch` (2) | `renut_engine/cpu/tw2de_switch_buttons.cpp` is excluded; it rewrites Switch button glyphs, which the low-settings target does not use |

Fixed: the four are stubbed in `src/renut_engine_stubs.cpp` with DEBT comments.
`FnxfXiiiLrBudgetedWalk` is gone with the exclusion of `cpu/tw2de_mover_diag.cpp`,
so the recompiled `sub_8279AB20` runs the walk without tw2de's time budget; the
other three are no-ops (original button glyphs, one missing log line).

## 5. Closed in the first pass (`3035fce` to `edaf688`)

- `renut_engine/perf/frame_stats.cpp`, `renut_engine/profiler/profiler.cpp` added
  to the build (`d08f987`).
- `renut_engine/cpu/tw2de_tw2_stubs.cpp` excluded: tw2de's own stand-in for the
  FF-only sources duplicates `RenderHeight`, `TextsInit`, `FnxfXiiiLrLoadFadeHold`
  and the render cvars once the real `cpu/` files compile.
- `o1heap.c`, `smolv.cpp`, `fmt` `src/format.cc` vendored unmodified (`909fee7`).
- bionic `getcontext`/`setcontext`/`swapcontext`/`makecontext` and
  `pthread_cond_clockwait` implemented in `src/renut_android_compat.cpp`
  (`1e83635`), ucontext offsets measured with NDK clang.
- Console cvars, stall-dump notes, the GLSL header blob, `g_tw2de_store_cards`
  and `OpenAndroidContentFileDescriptor` stubbed with DEBT comments
  (`1e8307f`), plus `RexSwitchPerfCount` (`edaf688`).
- fsr1, fsr3, compile_notice, achievement_popup and the nx shader scan stubbed
  (`85a01f0`), each with a comment naming what is off.
- `FLAGS_tw2de_scene_width/height_storage_` stubs removed: the real definitions
  live in `cpu/tw2de_scene_size.cpp` (`31b8d43`).
- `renut_engine/cpu/tw2de_job_diag.cpp` excluded: it and `tw2de_job_check.cpp`
  both define the `tw2de_diag_jobs` cvar (`31b8d43`).

## 7. Known drift, not stubbed

`rex::system::XObject::Release` and `rex::system::kernel_state` were on the
original list. They are referenced from inside the prebuilt `librexruntime.a`
while the vendored header defines `Release` inline, so this is archive/header
drift and a local definition risks a duplicate. The honest fix is rebuilding that
archive from the vendored SDK headers. They did not appear in the `edaf688`
uncapped list, so they are currently resolved by whatever object order the link
uses; treat them as latent.

## What the CI run proves

With `TW2_WITH_RENUT=ON`, codegen over `game_bin/default.xex` and
`-Wl,--error-limit=0`, the run's link either succeeds or prints every remaining
undefined symbol in one pass, including the 179 guest entry points. That is the
first measurement of whether the engine and the recompiled game agree.
