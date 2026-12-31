cmake_minimum_required(VERSION 3.25)
project(witcher2_android LANGUAGES C CXX)

# 23, not 20: the engine and the pinned SDK both use std::byteswap, which is C++23.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-march=armv8.2-a+fp16+dotprod)

file(GLOB_RECURSE RECOMP_SOURCES CONFIGURE_DEPENDS "generated_src/*.cpp")
# work913: fail at configure, not at the phone. With generated_src absent
# or registry-only the glob is empty/<2 and the library still configured
# and could link a game-less .so; CI guards this on the codegen path, the
# build graph itself did not.
list(LENGTH RECOMP_SOURCES _tw2_recomp_count)
if(_tw2_recomp_count LESS 2)
    message(FATAL_ERROR
        "generated_src has ${_tw2_recomp_count} .cpp file(s); the recompiled "
        "game sources are missing (restore the generated-src cache or run codegen).")
endif()

# The tw2de renderer path (renut_engine, plume/Vulkan) is opt-in: it needs the
# vendored renut tree plus its prebuilt glslang/zstd. Off, the app builds and
# runs exactly the legacy src/vk_renderer.cpp path that v38 shipped.
option(TW2_WITH_RENUT "Build the tw2de renut_engine renderer path" OFF)

add_library(witcher2_port SHARED
    ${RECOMP_SOURCES}
    src/android_bridge.cpp
    src/xex_loader.cpp
    src/vk_renderer.cpp
    src/renderer_select.cpp
    src/tw2_graphics_selftest.cpp
    src/tw2_vfs.cpp
    src/tw2_hle_runtime.cpp
    src/tw2_import_overrides.cpp
    src/tw2_guest_probes.cpp
    src/tw2_guest_pc.cpp
    src/tw2_guest_function_starts.cpp
    src/tw2_indirect_guard.cpp
    src/tw2_uncompiled_call.cpp
    src/tw2_missing_funcs.cpp
    src/tw2_import_stubs.cpp
    src/ppc_runtime.cpp
    src/xenos_gpu.cpp
    src/tw2_log.cpp
    # The Xenos Vulkan plugin loader (compiled with the pinned SDK; the runtime calls into it through
    # a C boundary so no translation unit ever sees both SDKs).
    src/tw2_gpu_plugin.cpp
    # tw2de (2026-12-14, Turnip import): opens a Vulkan driver from app storage when driver.cfg asks for
    # one; does nothing and stays on the system driver otherwise.
    src/tw2_turnip.cpp
    # tw2de (2026-12-22): the frame the renderer presents, written to a file the player can send back.
    src/tw2_frame_capture.cpp
)

# Naming build (2026-12-29): guest recompiled code -O2 (was -O1); -fno-strict-aliasing because
# recompiled guest code type-puns freely. No runtime escape (build-time slice); if the screen
# regresses and the flag escapes do not restore it, this is the suspect and reverts alone.
set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_FLAGS "-O2 -g0 -fno-strict-aliasing")
set_source_files_properties(
    src/android_bridge.cpp
    src/xex_loader.cpp
    src/vk_renderer.cpp
    src/renderer_select.cpp
    src/tw2_graphics_selftest.cpp
    src/tw2_vfs.cpp
    src/tw2_hle_runtime.cpp
    src/tw2_import_overrides.cpp
    src/tw2_guest_probes.cpp
    src/tw2_guest_pc.cpp
    src/tw2_guest_function_starts.cpp
    src/tw2_indirect_guard.cpp
    src/tw2_uncompiled_call.cpp
    src/tw2_missing_funcs.cpp
    src/tw2_import_stubs.cpp
    src/ppc_runtime.cpp
    src/xenos_gpu.cpp
    src/tw2_log.cpp
    src/tw2_gpu_plugin.cpp
    PROPERTIES COMPILE_FLAGS "-O3"
)

# tw2de (2026-12-17): the build stamp names the commit, not just the compile minute. Two builds on the same night
# compile minutes apart, and the digest's "build Dec 17 2026 01:37:11" could not say which APK produced a run without
# reasoning about publish times. The stamp now carries the short commit as well, so a log answers that itself.
execute_process(
    COMMAND git rev-parse --short=7 HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE TW2_GIT_SHA
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT TW2_GIT_SHA)
    set(TW2_GIT_SHA "unknown")
endif()

target_compile_definitions(witcher2_port PRIVATE
    REXGLUE_PLATFORM_ANDROID=1
    TW2_GIT_SHA="${TW2_GIT_SHA}"
)

target_include_directories(witcher2_port PRIVATE
    src
    generated_src
    upstream/rexglue-sdk
    upstream/rexglue-sdk/include
    upstream/rexglue-sdk/src
    upstream/rexglue-sdk/thirdparty
    upstream/rexglue-sdk/thirdparty/cli11/include
    upstream/rexglue-sdk/thirdparty/fmt/include
    upstream/rexglue-sdk/thirdparty/simde
    upstream/rexglue-sdk/thirdparty/simde/simde
    upstream/rexglue-sdk/thirdparty/spdlog/include
    upstream/rexglue-sdk/thirdparty/disruptorplus/include
    upstream/rexglue-sdk/thirdparty/utfcpp/source
    upstream/rexglue-sdk/thirdparty/xxhash
    upstream/rexglue-sdk/thirdparty/tomlplusplus/include
)

find_library(ANDROID_LIB android REQUIRED)
find_library(LOG_LIB log REQUIRED)
find_library(VULKAN_LIB vulkan REQUIRED)

target_link_libraries(witcher2_port
    ${ANDROID_LIB}
    ${LOG_LIB}
    ${VULKAN_LIB}
)

# --- custom Vulkan driver (Turnip) -----------------------------------------
# tw2de (2026-12-14): libadrenotools, vendored at third_party/libadrenotools (BSD-2-Clause, pinned in its
# VENDORED.txt), opens a driver .so from app storage in its own linker namespace. It needs the hook
# libraries next to the app's other libraries, so they are built as separate .so files and packaged.
# Optional: with the tree missing the build still succeeds and the port stays on the system driver.
if(ANDROID AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libadrenotools/CMakeLists.txt")
    # libadrenotools' own CMakeLists declares add_library(adrenotools) with no
    # STATIC/SHARED, so BUILD_SHARED_LIBS decides. The packaging step copies
    # only the four hook .so files, never a libadrenotools.so: if that variable
    # were ever ON, libwitcher2_port.so would gain a DT_NEEDED the APK does not
    # carry and loadLibrary would fail. Pin it OFF here; every other library
    # in this file (witcher2_port, rexgpu-xenos, the hooks) names SHARED
    # explicitly, so nothing else changes.
    set(BUILD_SHARED_LIBS OFF)
    add_subdirectory(third_party/libadrenotools EXCLUDE_FROM_ALL)
    target_link_libraries(witcher2_port adrenotools)
    # EXCLUDE_FROM_ALL means the hook libraries are only built when something asks for them, and the
    # loader asks at run time, by name, from the app's lib directory. Without this they are never built
    # and adrenotools_open_libvulkan fails on a missing libhook_impl.so.
    add_dependencies(witcher2_port adrenotools hook_impl main_hook file_redirect_hook gsl_alloc_hook)
    target_compile_definitions(witcher2_port PRIVATE TW2_WITH_ADRENOTOOLS=1)
    message(STATUS "adrenotools: vendored driver loader at third_party/libadrenotools")
elseif(ANDROID)
    message(STATUS "adrenotools: third_party/libadrenotools absent; the port stays on the system Vulkan driver")
endif()

# --- tw2de renderer path ---------------------------------------------------
# Turned on with -DTW2_WITH_RENUT=ON once the tree is vendored at renut_engine/
# (the ported engine) and renut_thirdparty/ (glslang + zstd static libs for
# arm64). Both are produced by the tw2de bring-up, not by CI from scratch, so a
# missing tree is a configure error, not a silent downgrade to legacy.
if(TW2_WITH_RENUT)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/backend/video.cpp")
        message(FATAL_ERROR
            "TW2_WITH_RENUT=ON but renut_engine/ is not vendored. Expected "
            "renut_engine/gpu/backend/video.cpp and renut_thirdparty/lib.")
    endif()
    # GLOB_RECURSE crosses directories, so the top level needs its own plain
    # glob; without that the recursive one also swallows cpu/, profiler/ and me/,
    # which are console-only sources this port does not build.
    file(GLOB_RECURSE RENUT_GPU_SOURCES CONFIGURE_DEPENDS "renut_engine/gpu/*.cpp")
    file(GLOB RENUT_TOP_SOURCES CONFIGURE_DEPENDS "renut_engine/*.cpp")
    # cpu/: the game-side tuning and hooks the gpu/ code calls into. Its five
    # console-only files are excluded below.
    file(GLOB RENUT_CPU_SOURCES CONFIGURE_DEPENDS "renut_engine/cpu/*.cpp")
    # perf/ and profiler/ sit outside the three globs above (the plain top-level
    # glob exists precisely so the recursive one does not swallow them), but the
    # engine calls both on every frame: frame_stats from the render thread and the
    # video backend, the profiler boundary from the D3D hooks.
    set(RENUT_SOURCES ${RENUT_GPU_SOURCES} ${RENUT_TOP_SOURCES} ${RENUT_CPU_SOURCES}
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/perf/frame_stats.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/profiler/profiler.cpp")
    # Sources this port does not build, because their inputs do not exist here:
    #  - compile_notice.cpp / achievement_popup.cpp: Switch-only UI overlays, they
    #    include deko3d shader blobs generated only for the Switch back end.
    #  - shader_prepass_switch.cpp: the Switch prepass; Android uses prepass_android.
    #  - fsr1.cpp / fsr3.cpp: AMD upscalers. At 540p low they are dead weight and
    #    their shader blobs are not in the tree.
    # Nothing is stubbed: excluded sources are simply not compiled.
    set(RENUT_EXCLUDE
        # tw2de_job_check.cpp and tw2de_job_diag.cpp both define the
        # tw2de_diag_jobs cvar, so building both is a duplicate at link. The
        # diag file is a measurement pass (its own header says "no change in
        # behaviour"); the check file is the one whose hooks the engine calls.
        "renut_engine/cpu/tw2de_job_diag.cpp"
        # tw2de's own stand-in for the FF-only sources, written while those were
        # out of the build. The real ones are in cpu/ now (tw2de_render_resolution,
        # tw2de_texts, tw2de_load_fade_fix), so keeping it duplicates RenderHeight,
        # TextsInit, FnxfXiiiLrLoadFadeHold and the render cvars at link.
        "renut_engine/cpu/tw2de_tw2_stubs.cpp"
        "renut_engine/gpu/backend/compile_notice.cpp"
        "renut_engine/gpu/backend/achievement_popup.cpp"
        "renut_engine/gpu/nx_shaders/shader_prepass_switch.cpp"
        "renut_engine/gpu/render/fsr1.cpp"
        "renut_engine/gpu/render/fsr3.cpp"
        # tw2de (2026-12-06, Android port): these three only build against the
        # console: boot_menu_switch.cpp and shader_scan.cpp include switch.h,
        # and the engine's own native_window.cpp is written against the Switch
        # window API. The Android window comes from the vendored reNut source
        # that replaces it, so nothing here is stubbed.
        "renut_engine/gpu/nx_shaders/boot_menu_switch.cpp"
        "renut_engine/gpu/nx_shaders/shader_scan.cpp"
        # The engine's window lookup goes through SDL; this port owns the window
        # (src/renut_window.cpp implements the same two entry points).
        "renut_engine/gpu/backend/native_window.cpp"
        # cpu/ files that only build for the console: they include switch.h or
        # the Horizon GPU/UI headers.
        "renut_engine/cpu/tw2de_camera_speed.cpp"
        "renut_engine/cpu/tw2de_handheld_gpu.cpp"
        "renut_engine/cpu/tw2de_native_locks.cpp"
        "renut_engine/cpu/tw2de_switch_buttons.cpp"
        "renut_engine/cpu/tw2de_switch_ui.cpp"
        # Needs FFmpeg's libavcodec headers, which this tree does not carry. It is
        # the USM cutscene decoder: excluded, so in-game movies will not play. The
        # renderer path does not depend on it.
        "renut_engine/cpu/tw2de_usm_ffmpeg.cpp"
        # Its job-mover hook wraps sub_8279AB20 in tw2de's own budgeted walk
        # (FnxfXiiiLrBudgetedWalk), which lives in tw2de's app sources and is not
        # vendored. Excluding the file leaves the recompiled sub_8279AB20 in
        # charge, so the walk still runs, just without the time budget and the
        # tw2de_mover_budget / tw2de_diag_block_mover diagnostics. Nothing else
        # in the tree reads those two cvars.
        "renut_engine/cpu/tw2de_mover_diag.cpp")
    # The ReXGlue runtime boot proof. Compiled here because it needs the engine's SDK headers. Off at run time unless
    # tw2-rexruntime.flag exists, so the default boot is unchanged.
    list(APPEND RENUT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/rex_boot.cpp")
    foreach(_src ${RENUT_EXCLUDE})
        list(REMOVE_ITEM RENUT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
    endforeach()
    # tw2de (2026-12-20, the black screen): the USM movie decoder, when an FFmpeg for this ABI is provided.
    #
    # renut_engine/cpu/tw2de_usm_ffmpeg.cpp decodes the game's .usm cutscene movies on the host and writes the pictures
    # into the guest's output planes; it is the port's own movie path. It is in the exclusion list above only because
    # this tree carries no libavcodec headers, and the port's note on that line says what that costs: "excluded, so
    # in-game movies will not play". CI builds a minimal FFmpeg for arm64 and passes its prefix in TW2_FFMPEG_ROOT,
    # which puts the file back; with no prefix the build is exactly what it was, so this is one variable to revert.
    set(TW2_FFMPEG_ROOT "" CACHE PATH "Prefix of an FFmpeg built for the Android ABI (include/libavcodec/avcodec.h)")
    set(TW2_FFMPEG_ON OFF)
    if(TW2_FFMPEG_ROOT AND EXISTS "${TW2_FFMPEG_ROOT}/include/libavcodec/avcodec.h"
       AND EXISTS "${TW2_FFMPEG_ROOT}/lib/libavcodec.a"
       AND EXISTS "${TW2_FFMPEG_ROOT}/lib/libavutil.a")
        list(APPEND RENUT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/cpu/tw2de_usm_ffmpeg.cpp")
        set(TW2_FFMPEG_ON ON)
        message(STATUS "tw2de: USM movie decoder ON, FFmpeg at ${TW2_FFMPEG_ROOT}")
    elseif(TW2_FFMPEG_ROOT)
        # work913: an explicitly passed prefix that is incomplete is an
        # error, not a silent decoder-less build. Header-only used to turn
        # the decoder ON and fail at link; header-missing turned it OFF
        # with only a STATUS line. Empty root stays the deliberate OFF.
        message(FATAL_ERROR
            "TW2_FFMPEG_ROOT=${TW2_FFMPEG_ROOT} is set but incomplete: need "
            "include/libavcodec/avcodec.h, lib/libavcodec.a and lib/libavutil.a.")
    else()
        message(STATUS "tw2de: USM movie decoder OFF (no FFmpeg prefix): in-game movies will not play")
    endif()
    list(LENGTH RENUT_SOURCES _renut_count)
    message(STATUS "tw2de renderer: ${_renut_count} source files")
    # The engine was written against tw2de's own SDK, which has APIs the pinned
    # codegen SDK does not (rex::memory::MarkStoreCardsAt and friends). Its sources
    # therefore compile in their own object library with that SDK's headers first,
    # while the port's src/ and the generated game code keep the pinned SDK. That
    # is the two-SDK separation, kept at the build-graph level so no translation
    # unit sees both.
    # tw2de (2026-12-23, batch 5a G1): the translator tag must cover the translator's own
    # sources, not just the GLSL header blob and a hand-bumped version: one forgotten bump
    # resurrects stale GLSL/SPIR-V from the on-device shader store (and the pipeline cache,
    # whose sidecar enforces the same tag) with no log evidence. Hash the inputs at
    # configure time into a generated stamp header xenos_glsl.cpp folds into
    # TranslatorTag(); CMAKE_CONFIGURE_DEPENDS re-runs this when an input changes, so the
    # stamp (and only then the store) invalidates exactly when translation can change.
    # A missing input falls back to folding the git SHA, so the tag still varies per
    # commit rather than silently freezing.
    # work732 note (alpha-spec must-do, closed): src/xr_glsl_header_blob.cpp is
    # deliberately NOT in this list -- TranslatorTag() FNV-hashes the blob text
    # itself (g_xrGlslHeader, xenos_glsl.cpp), and shader_common_glsl.h below
    # covers the source it is generated from, so a header/blob change (e.g.
    # constant 903 becoming a real layout(constant_id)) changes the tag twice
    # over and the shader store retranslates once. Adding the blob here would
    # only force one more cold retranslate for no coverage. Do not touch
    # xenos_glsl.cpp just to comment on this: it IS a stamp input.
    set(_tw2_translator_inputs
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/shader_recompiler.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp/shader_recompiler.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp/shader_common_glsl.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp/shader_common.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp/tw2de_bool_spec.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp/tw2de_pred_select.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/nx_shaders/xenos_glsl.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/nx_shaders/glsl_spirv.cpp")
    set(_tw2_translator_stamp_input "")
    foreach(_tw2_input IN LISTS _tw2_translator_inputs)
        if(EXISTS "${_tw2_input}")
            file(SHA256 "${_tw2_input}" _tw2_input_hash)
            string(APPEND _tw2_translator_stamp_input "${_tw2_input}:${_tw2_input_hash}\n")
        else()
            string(APPEND _tw2_translator_stamp_input "${_tw2_input}:MISSING git:${TW2_GIT_SHA}\n")
            message(WARNING "tw2de: translator stamp input missing: ${_tw2_input} (git SHA folded instead)")
        endif()
    endforeach()
    string(SHA256 _tw2_translator_sha "${_tw2_translator_stamp_input}")
    string(SUBSTRING "${_tw2_translator_sha}" 0 16 _tw2_translator_stamp_hex)
    set(_tw2_translator_stamp_h "${CMAKE_CURRENT_BINARY_DIR}/tw2_translator_stamp.h")
    set(_tw2_translator_stamp_content
        "#pragma once\n// Generated by CMakeLists.txt (batch 5a G1): SHA-256 of the translator inputs, first 64 bits.\nstatic constexpr unsigned long long kTranslatorSourceStamp = 0x${_tw2_translator_stamp_hex}ull;\n")
    set(_tw2_translator_stamp_old "")
    if(EXISTS "${_tw2_translator_stamp_h}")
        file(READ "${_tw2_translator_stamp_h}" _tw2_translator_stamp_old)
    endif()
    if(NOT _tw2_translator_stamp_old STREQUAL _tw2_translator_stamp_content)
        file(WRITE "${_tw2_translator_stamp_h}" "${_tw2_translator_stamp_content}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_tw2_translator_inputs})
    message(STATUS "tw2de: translator source stamp 0x${_tw2_translator_stamp_hex}")
    add_library(tw2_renut_objects OBJECT ${RENUT_SOURCES})
    # tw2de (2026-12-20): the commit stamp the recap line prints. It was defined on witcher2_port only, and
    # src/rex_boot.cpp is compiled here instead, so every recap said "commit unknown" while the banner a few lines
    # above it named the commit: two build stamps in one log, and the wrong one in the line that gets quoted back.
    target_compile_definitions(tw2_renut_objects PRIVATE TW2_GIT_SHA="${TW2_GIT_SHA}")
    target_compile_definitions(tw2_renut_objects PRIVATE RENUT_RECOMP=1 RENUT_SHADER_STORE=1)
    target_compile_options(tw2_renut_objects PRIVATE -O3)
    target_include_directories(tw2_renut_objects PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/tw2desdk
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/shim
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/volk
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/o1heap
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/smolv
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/zstd
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/sdl3
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/glslang
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/spirv-headers
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xxhash
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume/contrib/VulkanMemoryAllocator/include
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/shaders
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/nx_shaders
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/spdlog/include
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/simde
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/tomlplusplus/include
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/utfcpp/source
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/disruptorplus/include
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/cli11/include
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/vulkan-headers/include
    )
    if(TW2_FFMPEG_ON)
        target_include_directories(tw2_renut_objects PRIVATE "${TW2_FFMPEG_ROOT}/include")
    endif()
    set_source_files_properties(${RENUT_SOURCES}
        PROPERTIES COMPILE_FLAGS "-include ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/nx_shaders/xr_pch.h")
    target_sources(witcher2_port PRIVATE $<TARGET_OBJECTS:tw2_renut_objects>)
    # xxHash is what the engine hashes shader payloads with; header-only it would
    # leave XXH3_64bits undefined at link, so the implementation comes along.
    target_sources(witcher2_port PRIVATE
        # Implementations the engine links against but that were missing from the
        # tree (only their headers were vendored):
        #  - o1heap.c: pavel-kirienko/o1heap, master as of 2026-12-06. The guest
        #    heap allocator guest_records.cpp calls.
        #  - smolv.cpp: aras-p/smol-v, main as of 2026-12-06. SPIR-V compression
        #    for the shader library and the texture paths.
        #  - fmt_format.cc: fmt 12.1.0's src/format.cc. fmt's non-inline
        #    vprintln was undefined with only the headers vendored.
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/o1heap.c
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/smolv.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/fmt_format.cc
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/xxhash.c
        # The Xenos shader recompiler the engine calls at runtime (ShaderRecompiler::recompile).
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/shader_recompiler.cpp)
    # shader_recompiler.cpp is written against the engine's precompiled header.
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/shader_recompiler.cpp
        PROPERTIES COMPILE_FLAGS "-include ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/nx_shaders/xr_pch.h")
    # The SDK's allocator and mutex hooks are written for glibc's -Wl,--wrap
    # scheme, whose __real_* counterparts do not exist in bionic: with the wrap
    # flags on, the link asked for __real_malloc, __real__malloc_r,
    # __real___malloc_lock and five more. They are not replaced by hand-written
    # __real_* functions, because a call to malloc inside such a function is
    # itself wrapped and recurses. Without the flags the SDK's __wrap_* functions
    # are simply never referenced and the allocator goes straight to libc, which
    # is what this port wants.
    # plume's Vulkan back end. Without this the engine's every plume::RenderDevice
    # call is an undefined symbol at link. The vendored file is reNut-android's
    # Android-capable version, not tw2de's desktop one.
    target_sources(witcher2_port PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/renut_window.cpp
        # Bionic has no getcontext/setcontext/swapcontext/makecontext and no
        # pthread_cond_clockwait before API 30; the engine's fibers and its sync
        # code call both. Measured mcontext offsets live in that file.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/renut_android_compat.cpp
        # tw2de's app-level glue (render cvars, stall diagnostics, the GLSL header
        # blob, the Android content-file open). Every stub there carries a DEBT
        # comment naming what is off because of it.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/renut_console_stubs.cpp
        # The GLSL header text the Xenos translator prepends (generated from
        # renut_thirdparty/include/xenosrecomp/shader_common_glsl.h).
        ${CMAKE_CURRENT_SOURCE_DIR}/src/xr_glsl_header_blob.cpp
        # The SDK's own host-side sources for the pieces the prebuilt
        # librexruntime.a does not contain. Run #199's link named them as
        # undefined: the kernel's Nt*/Ob* object-manager exports and the
        # XeCrypt/XeKeys exports. Both compile for Android as they are, except for
        # one u8 string literal that libc++ cannot convert to std::string_view,
        # which tools/patches/rexglue_android.py rewrites. Checked for duplicate
        # definitions against the archive: neither redefines a strong symbol it
        # already has.
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/src/kernel/xboxkrnl/xboxkrnl_ob.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/src/kernel/xboxkrnl/xboxkrnl_crypt.cpp
        # xboxkrnl_crypt.cpp's AES comes from the SDK's vendored aes_128, which its
        # own build compiles and this tree never did (run #202 reported
        # aes_key_schedule_128, aes_encrypt_128 and aes_decrypt_128 undefined). Not
        # thirdparty/aes_128/main.c: that is the upstream test harness, with a main().
        ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/thirdparty/aes_128/aes.c
        # src/audio/audio_system.cpp is deliberately NOT built. Run #202 showed it
        # drags in the whole XmaDecoder implementation (ctor, dtor, Setup, Shutdown,
        # Pause, Resume) and, through the SDK headers, XObject::Retain/Release and
        # kernel_state(); the decoder itself needs FFmpeg, which this tree has no
        # headers for. Its three entry points are stubbed in that file instead.
        #
        # Input, XMA and the six display cvars have no Android-buildable source
        # here (SDL input driver, FFmpeg, imgui), so they are stubbed there, each
        # with a DEBT note naming what is off because of it.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/renut_host_glue.cpp
        # Audio output slice (2026-12-29): AAudio device behind
        # tw2-audio-output.txt. libaaudio is dlopen'd at runtime, so no
        # link dependency / minSdk floor is added here.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/tw2_audio_output.cpp
        # XMA decode (2026-12-29): pinned SDK XMA TUs (BSD-3), compiled only
        # when CI FFmpeg (xenia fork, xmaframes) is present. The four
        # archive-called entry points are renamed in xma_decoder.cpp so the
        # glue wrappers stay the symbols librexruntime.a binds to: they
        # forward to a real decoder once Setup ran, and fail safe (return 0)
        # before that / when tw2-xma-off.txt is present.
        $<$<BOOL:${TW2_FFMPEG_ON}>:${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/src/audio/xma_decoder.cpp>
        $<$<BOOL:${TW2_FFMPEG_ON}>:${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/src/audio/xma_context.cpp>
        $<$<BOOL:${TW2_FFMPEG_ON}>:${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/src/audio/xma_register_file.cpp>
        # The five engine sources whose inputs are Switch-only (FSR, the compile
        # notice and achievement overlays, the shader prepass scan). Stubbed with
        # a DEBT comment each; the headers are included so the compiler checks the
        # signatures.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/renut_engine_stubs.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume/plume_vulkan.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume/plume_vulkan_tw2de_ext.cpp)
    # RENUT_SHADER_STORE: the on-device shader store (nx_shaders/shader_store.cpp
    # plus prepass_android.cpp) instead of the Switch's shader cache file. It is
    # what defines the cache globals shader_library.cpp exports.
    target_compile_definitions(witcher2_port PRIVATE TW2_WITH_RENUT=1 RENUT_RECOMP=1 RENUT_SHADER_STORE=1)
    # BEFORE: the engine and the SDK runtime are built against fmt 12 (vendored
    # below); the pinned codegen SDK ships an older fmt, and mixing the two leaves
    # fmt::v12 symbols undefined.
    target_include_directories(witcher2_port BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include)
    target_include_directories(witcher2_port PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume/contrib/VulkanMemoryAllocator/include
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/shim
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xenosrecomp
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/uam
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/volk
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/o1heap
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/smolv
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/zstd
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/sdl3
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/glslang
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/spirv-headers
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xxhash
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/shaders
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_engine/gpu/nx_shaders
    )
    # Plain signature to match the target_link_libraries at the top of the file:
    # CMake refuses to mix keyword and plain signatures on one target.
    target_link_libraries(witcher2_port
        # Static archives, all aarch64 (verified with llvm-objdump). glslang's
        # default resource limits are compiled into our glsl_spirv.cpp instead of
        # linked, so libglslang-default-resource-limits.a is not needed.
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libglslang.a
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libSPIRV.a
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libMachineIndependent.a
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libGenericCodeGen.a
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libOSDependent.a
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libOGLCompiler.a
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/libzstd.a
        # cpu/tw2de_native_zlib.cpp is the engine's real zlib path (guest
        # sub_82C93B98): inflate/inflateInit2_/inflateEnd/zlibVersion. The NDK
        # sysroot ships libz.so for android-29, so this is a link, not a port.
        z
        # The ReXGlue SDK runtime, built for Android from tw2de's SDK revision (the
        # one the engine was written against; the v38-era SDK lacks the APIs its
        # sources use). 151 objects, aarch64.
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/lib/librexruntime.a
    )
    # tw2de (2026-12-20): the USM movie decoder's FFmpeg (CI builds it minimal: mpeg1video/mpeg2video only, static).
    if(TW2_FFMPEG_ON)
        target_include_directories(witcher2_port PRIVATE "${TW2_FFMPEG_ROOT}/include")
        target_compile_definitions(witcher2_port PRIVATE TW2_XMA_ON=1)
        set_source_files_properties(
            ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk/src/audio/xma_decoder.cpp
            PROPERTIES COMPILE_DEFINITIONS
            "AllocateContext=AllocateContextReal;ReleaseContext=ReleaseContextReal;BlockOnContext=BlockOnContextReal;WriteRegister=WriteRegisterReal;ReadRegister=ReadRegisterReal")
        target_link_libraries(witcher2_port
            ${TW2_FFMPEG_ROOT}/lib/libavcodec.a
            ${TW2_FFMPEG_ROOT}/lib/libavutil.a
            z
            m)
        message(STATUS "tw2de: linking FFmpeg ${TW2_FFMPEG_ROOT}/lib/libavcodec.a")
    endif()

    # --- ReXGlue Xenos GPU plugin (Vulkan) ---------------------------------
    # Without this the real runtime boots headless: it runs the guest and has nothing that turns the
    # guest's PM4 packets into Vulkan work, which is exactly the state v71 was in ("Runtime initialized
    # without graphics system"). This is the SDK's own Xenos GPU emulation, built from the pinned SDK
    # because that is the revision which carries the Vulkan backend; the headers on the plugin
    # boundary (rex/system/gpu_plugin.h, rex/system/interfaces/graphics.h) are identical in both SDKs,
    # which is what lets it talk to the runtime compiled into the app library.
    set(REXGPU_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/upstream/rexglue-sdk)
    # tw2de (2026-12-09): the vendored SDK is trimmed. Run 48404330584 stopped at configure with "Cannot find
    # source file: .../upstream/rexglue-sdk/src/ui/surface_android.cpp", and the globs below it matched nothing,
    # so the target had no sources at all. This repo links the prebuilt librexruntime.a (renut_thirdparty/lib)
    # and carries the SDK's include/ tree and the runtime's sources, not the renderer's: there is no
    # src/graphics/ and no src/ui/. The target is guarded rather than deleted - vendor the SDK's full source
    # tree and it comes back exactly as written below.
    if(EXISTS "${REXGPU_ROOT}/src/ui/surface_android.cpp"
       AND EXISTS "${REXGPU_ROOT}/src/graphics/vulkan")
    message(STATUS "rexgpu-xenos: building the SDK's Xenos Vulkan plugin from ${REXGPU_ROOT}")
    file(GLOB REXGPU_SOURCES
        ${REXGPU_ROOT}/src/graphics/*.cpp
        ${REXGPU_ROOT}/src/graphics/vulkan/*.cpp
        ${REXGPU_ROOT}/src/graphics/pipeline/shader/spirv*.cpp
        ${REXGPU_ROOT}/src/ui/vulkan/*.cpp)
    list(APPEND REXGPU_SOURCES
        ${REXGPU_ROOT}/src/ui/surface_android.cpp
        # Weak stand-in for libadrenotools, which this port does not ship.
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/src/adrenotools_stub.cpp)
    add_library(rexgpu-xenos SHARED ${REXGPU_SOURCES})
    target_compile_definitions(rexgpu-xenos PRIVATE
        REXGLUE_PLATFORM_ANDROID=1
        REX_HAS_VULKAN=1)
    # The SDK force-includes rex/cvar.h through its precompiled header; without it the
    # REXCVAR_DEFINE_BOOL lines in the shader translator do not expand at all.
    target_compile_options(rexgpu-xenos PRIVATE
        -include ${REXGPU_ROOT}/include/rex/cvar.h
        -Wno-unused-variable
        -O2)
    target_include_directories(rexgpu-xenos PRIVATE
        ${REXGPU_ROOT}
        ${REXGPU_ROOT}/include
        ${REXGPU_ROOT}/src
        ${REXGPU_ROOT}/thirdparty/fmt/include
        ${REXGPU_ROOT}/thirdparty/spdlog/include
        ${REXGPU_ROOT}/thirdparty/tomlplusplus/include
        ${REXGPU_ROOT}/thirdparty/simde
        ${REXGPU_ROOT}/thirdparty/utfcpp/source
        ${REXGPU_ROOT}/thirdparty/cli11/include
        ${REXGPU_ROOT}/thirdparty/xxhash
        ${REXGPU_ROOT}/thirdparty/disruptorplus/include
        ${REXGPU_ROOT}/thirdparty/vulkan-headers/include
        ${REXGPU_ROOT}/thirdparty/renderdoc
        # VulkanMemoryAllocator, glslang's SPIRV builder and the SPIR-V headers already vendored for
        # the renut path are the same inputs this backend needs.
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_plume/contrib/VulkanMemoryAllocator/include
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/glslang
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/spirv-headers
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/sdl3
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/volk
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/include/xxhash
        # spirv-tools/libspirv.h and adrenotools/driver.h: neither library is vendored, both are
        # optional at run time, and both shims say so at the top of the file.
        ${CMAKE_CURRENT_SOURCE_DIR}/renut_thirdparty/shim)
    # The plugin takes the SDK's own state (memory, kernel, logging) from the app library it ships
    # beside, so the process has one copy of that state instead of two.
    target_link_libraries(rexgpu-xenos PRIVATE
        witcher2_port
        ${VULKAN_LIB}
        ${ANDROID_LIB}
        ${LOG_LIB})
    else()
    # The port's own renderer draws the guest's Direct3D itself (tw2de_renderer=renut, src/rex_boot.cpp), so
    # this build is not headless without the plugin; the plugin is the fallback for when that renderer is not
    # up, and it needs the SDK's full source tree.
    message(STATUS "rexgpu-xenos: plugin target OFF - the vendored SDK has no src/graphics/ or src/ui/surface_android.cpp")
    endif()
endif()
