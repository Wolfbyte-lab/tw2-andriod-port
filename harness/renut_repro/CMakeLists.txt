# Tier 2/3 host repro: the real renut engine compiled for x86-64 Linux and
# run headless on Mesa lavapipe. No guest, no game data, no generated_src.
# glslang is compiled from the vendored sources (the prebuilts are aarch64);
# librexruntime is replaced by harness stubs (stubs.cpp) against the vendored
# tw2desdk headers. See break-wall-host-harness.md tiers 2/3.
cmake_minimum_required(VERSION 3.25)
project(tw2_renut_repro LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
option(TW2_RENUT_SANITIZE "ASan+UBSan on engine and harness code" ON)

get_filename_component(PORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
find_package(Threads REQUIRED)
find_library(ZSTD_LIB zstd REQUIRED)
find_library(Z_LIB z REQUIRED)

# Translator stamp header (root CMakeLists generates the same shape).
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tw2_translator_stamp.h"
  "#pragma once\nstatic constexpr unsigned long long kTranslatorSourceStamp = 0x746965723233ull;\n")

file(GLOB_RECURSE RENUT_GPU_SOURCES "${PORT_ROOT}/renut_engine/gpu/*.cpp")
file(GLOB RENUT_TOP_SOURCES "${PORT_ROOT}/renut_engine/*.cpp")
set(RENUT_EXCLUDE
  "${PORT_ROOT}/renut_engine/gpu/backend/compile_notice.cpp"
  "${PORT_ROOT}/renut_engine/gpu/backend/achievement_popup.cpp"
  "${PORT_ROOT}/renut_engine/gpu/backend/native_window.cpp"
  "${PORT_ROOT}/renut_engine/gpu/nx_shaders/shader_prepass_switch.cpp"
  "${PORT_ROOT}/renut_engine/gpu/nx_shaders/boot_menu_switch.cpp"
  "${PORT_ROOT}/renut_engine/gpu/nx_shaders/shader_scan.cpp"
  "${PORT_ROOT}/renut_engine/gpu/render/fsr1.cpp"
  "${PORT_ROOT}/renut_engine/gpu/render/fsr3.cpp"
  # Switch/deko-guarded, inert on Linux/Vulkan; guest_gpu stubs in stubs.cpp
  # report the mapping off, as on the phone's Vulkan path.
  "${PORT_ROOT}/renut_engine/gpu/backend/guest_gpu_memory.cpp"
  "${PORT_ROOT}/renut_engine/gpu/backend/guest_gpu_probe.cpp"
  # Guest D3D entry hooks: Tier 3 calls DrawStateLocked directly with a
  # fabricated snapshot, so the hook layer (and its guest-function imports)
  # is not exercised. Fidelity divergence, stated in the tier23 report.
  "${PORT_ROOT}/renut_engine/gpu/d3d/hooks/device.cpp"
  "${PORT_ROOT}/renut_engine/gpu/d3d/hooks/draw.cpp"
  "${PORT_ROOT}/renut_engine/gpu/d3d/hooks/query.cpp"
  "${PORT_ROOT}/renut_engine/gpu/d3d/hooks/resource.cpp"
  # hooks/shader.cpp stays: FindShaderLocked/GetHostShader/declaration
  # layout are real renderer code Tier 3 exercises.
  "${PORT_ROOT}/renut_engine/gpu/d3d/hooks/state.cpp")
foreach(_src IN LISTS RENUT_EXCLUDE)
  list(REMOVE_ITEM RENUT_GPU_SOURCES "${_src}")
endforeach()
set(RENUT_SOURCES ${RENUT_GPU_SOURCES} ${RENUT_TOP_SOURCES}
  "${PORT_ROOT}/renut_engine/perf/frame_stats.cpp"
  "${PORT_ROOT}/renut_engine/profiler/profiler.cpp"
  "${PORT_ROOT}/src/renut_engine_stubs.cpp"
  "${PORT_ROOT}/src/renut_console_stubs.cpp"
  "${PORT_ROOT}/src/xr_glsl_header_blob.cpp"
  "${PORT_ROOT}/renut_thirdparty/src/shader_recompiler.cpp")

# Host glslang from apt (libglslang-dev): the vendored sources lack
# OSDependent/GenericCodeGen, and the prebuilts are aarch64. Distro headers
# and libraries together, never mixed with the vendored copy.
set(GLSLANG_LIBS glslang SPIRV MachineIndependent GenericCodeGen OSDependent
    glslang-default-resource-limits)

add_library(tw2_plume_host STATIC
  ${PORT_ROOT}/renut_plume/plume_vulkan.cpp
  ${PORT_ROOT}/renut_plume/plume_vulkan_tw2de_ext.cpp)
target_include_directories(tw2_plume_host PUBLIC
  ${PORT_ROOT}/renut_plume
  ${PORT_ROOT}/renut_thirdparty/include/volk
  ${PORT_ROOT}/renut_plume/contrib/Vulkan-Headers/include
  /usr/include/vulkan
  ${PORT_ROOT}/renut_plume/contrib/VulkanMemoryAllocator/include)
target_link_libraries(tw2_plume_host PUBLIC ${CMAKE_DL_LIBS} X11)

add_executable(renut_repro
  ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs.cpp
  ${RENUT_SOURCES}
  ${PORT_ROOT}/renut_thirdparty/src/fmt_format.cc
  ${PORT_ROOT}/renut_thirdparty/src/xxhash.c
  ${PORT_ROOT}/renut_thirdparty/src/smolv.cpp
  ${PORT_ROOT}/renut_thirdparty/src/o1heap.c)
# Exp-bias resolve conversion shader: generate its SPIR-V header at build
# time (the workflow generates frame_content's the same way; this keeps the
# fixture self-contained). video.cpp picks it up via __has_include.
find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
find_program(PYTHON3 python3 REQUIRED)
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/host_shaders/resolve_exp_ps.spirv.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/host_shaders"
  COMMAND ${GLSLANG_VALIDATOR} -V --target-env vulkan1.0 -S frag
          "${PORT_ROOT}/renut_engine/host_shaders/resolve_exp_ps.glsl"
          -o "${CMAKE_CURRENT_BINARY_DIR}/resolve_exp_ps.spv"
  COMMAND ${PYTHON3} "${PORT_ROOT}/harness/repro/embed_spirv.py"
          "${CMAKE_CURRENT_BINARY_DIR}/resolve_exp_ps.spv"
          "${CMAKE_CURRENT_BINARY_DIR}/host_shaders/resolve_exp_ps.spirv.h"
          g_resolve_exp_ps_spirv
  DEPENDS "${PORT_ROOT}/renut_engine/host_shaders/resolve_exp_ps.glsl"
  COMMENT "Generating resolve_exp_ps SPIR-V header")
add_custom_target(resolve_exp_spirv
  DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/host_shaders/resolve_exp_ps.spirv.h")
add_dependencies(renut_repro resolve_exp_spirv)
# Clean UI layer composite shader (F29), same generation shape.
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/host_shaders/clean_ui_ps.spirv.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/host_shaders"
  COMMAND ${GLSLANG_VALIDATOR} -V --target-env vulkan1.0 -S frag
          "${PORT_ROOT}/renut_engine/host_shaders/clean_ui_ps.glsl"
          -o "${CMAKE_CURRENT_BINARY_DIR}/clean_ui_ps.spv"
  COMMAND ${PYTHON3} "${PORT_ROOT}/harness/repro/embed_spirv.py"
          "${CMAKE_CURRENT_BINARY_DIR}/clean_ui_ps.spv"
          "${CMAKE_CURRENT_BINARY_DIR}/host_shaders/clean_ui_ps.spirv.h"
          g_clean_ui_ps_spirv
  DEPENDS "${PORT_ROOT}/renut_engine/host_shaders/clean_ui_ps.glsl"
  COMMENT "Generating clean_ui_ps SPIR-V header")
add_custom_target(clean_ui_spirv
  DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/host_shaders/clean_ui_ps.spirv.h")
add_dependencies(renut_repro clean_ui_spirv)

target_compile_definitions(renut_repro PRIVATE
  RENUT_RECOMP=1 RENUT_SHADER_STORE=1 TW2_GIT_SHA="tier23-host" TW2_RENUT_HOST=1
  # Host simde lacks the MXCSR rounding mask name rex/platform/fpscr.h uses.
  SIMDE_MM_ROUND_MASK=0x6000)
target_include_directories(renut_repro PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/shim
  ${CMAKE_CURRENT_BINARY_DIR}
  ${PORT_ROOT}/renut_thirdparty/include/tw2desdk
  ${PORT_ROOT}/renut_thirdparty/include
  ${PORT_ROOT}/renut_thirdparty/shim
  ${PORT_ROOT}/renut_thirdparty/include/xenosrecomp
  ${PORT_ROOT}/renut_thirdparty/include/volk
  ${PORT_ROOT}/renut_thirdparty/include/o1heap
  ${PORT_ROOT}/renut_thirdparty/include/smolv
  ${PORT_ROOT}/renut_thirdparty/include/zstd
  ${PORT_ROOT}/renut_thirdparty/include/sdl3
  /usr/include/glslang
  ${PORT_ROOT}/renut_thirdparty/include/spirv-headers
  ${PORT_ROOT}/renut_thirdparty/include/xxhash
  ${PORT_ROOT}
  ${PORT_ROOT}/renut_engine
  ${PORT_ROOT}/renut_plume
  ${PORT_ROOT}/renut_plume/contrib/VulkanMemoryAllocator/include
  ${PORT_ROOT}/renut_engine/gpu/shaders
  ${PORT_ROOT}/renut_engine/gpu/nx_shaders
  /usr/include)
set_source_files_properties(${RENUT_SOURCES}
  PROPERTIES COMPILE_FLAGS "-include ${PORT_ROOT}/renut_engine/gpu/nx_shaders/xr_pch.h -w")
target_compile_options(renut_repro PRIVATE -Wno-unused-parameter)
if(TW2_RENUT_SANITIZE)
  target_compile_options(renut_repro PRIVATE
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(renut_repro PRIVATE -fsanitize=address,undefined)
endif()
# Distro glslang is built -fno-rtti; match it in the one TU that touches
# TShader/TProgram or their typeinfo is undefined at link.
set_source_files_properties(
  "${PORT_ROOT}/renut_engine/gpu/nx_shaders/glsl_spirv.cpp"
  PROPERTIES COMPILE_OPTIONS "-fno-rtti")
target_link_libraries(renut_repro PRIVATE
  tw2_plume_host Threads::Threads ${GLSLANG_LIBS}
  SPIRV-Tools-opt SPIRV-Tools SPIRV-Tools-opt SPIRV-Tools
  ${ZSTD_LIB} ${Z_LIB} m ${CMAKE_DL_LIBS})
