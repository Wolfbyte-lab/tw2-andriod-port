# Linux host harness for the TW2 recompiled guest.
#
# Separate project from the port's own CMakeLists on purpose: the Android build is
# untouched by this file, and this build shares nothing with it but the sources.
# The pinned SDK is consumed the way its own docs describe, as a subdirectory, so
# the runtime we link here is the SDK's Linux build rather than the aarch64
# archive the APK links.
cmake_minimum_required(VERSION 3.25)
project(tw2_host_harness LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

get_filename_component(PORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(REX_SDK "${PORT_ROOT}/upstream/rexglue-sdk")

# Smoke switch: configure and build only the SDK runtime. This is the cheap check
# that the SDK builds on Linux at all, before the 288 MB of generated guest code
# is compiled.
option(TW2_HARNESS_SDK_ONLY "Build only the SDK runtime" OFF)

# Keep the SDK small: no tests, no profilers, no graphics backend. The harness
# attaches no graphics system, and the wall is reached before anything is drawn.
set(REXGLUE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(REXGLUE_ENABLE_TRACY OFF CACHE BOOL "" FORCE)
set(REXGLUE_ENABLE_PERF_COUNTERS OFF CACHE BOOL "" FORCE)
set(REXGLUE_ENABLE_FIDELITYFX OFF CACHE BOOL "" FORCE)
set(REXGLUE_USE_VULKAN ON CACHE BOOL "" FORCE)
set(REXGLUE_USE_D3D12 OFF CACHE BOOL "" FORCE)
# Same SDL settings the Android workflow uses when it builds this SDK on a runner.
set(SDL_X11_XSCRNSAVER OFF CACHE BOOL "" FORCE)
set(SDL_WAYLAND OFF CACHE BOOL "" FORCE)

add_subdirectory("${REX_SDK}" "${CMAKE_BINARY_DIR}/rexglue-sdk")

if(TW2_HARNESS_SDK_ONLY)
  message(STATUS "TW2_HARNESS_SDK_ONLY: configured the SDK only, nothing else to build")
  return()
endif()

# Include paths mirror the port's own list so the same headers resolve the same way.
set(TW2_INCLUDES
  ${PORT_ROOT}/src
  ${PORT_ROOT}/generated_src
  ${CMAKE_CURRENT_SOURCE_DIR}/shim
  ${REX_SDK}/include
  ${REX_SDK}/src
  ${REX_SDK}/thirdparty
  ${REX_SDK}/thirdparty/fmt/include
  ${REX_SDK}/thirdparty/spdlog/include
  ${REX_SDK}/thirdparty/simde
  ${REX_SDK}/thirdparty/simde/simde
  ${REX_SDK}/thirdparty/xxhash
  ${REX_SDK}/thirdparty/tomlplusplus/include
  ${REX_SDK}/thirdparty/utfcpp/source
  ${REX_SDK}/thirdparty/disruptorplus/include
  ${REX_SDK}/thirdparty/cli11/include
)

# --- the recompiled guest -------------------------------------------------
file(GLOB_RECURSE RECOMP_SOURCES "${PORT_ROOT}/generated_src/*.cpp")
add_library(tw2_guest STATIC ${RECOMP_SOURCES})
target_include_directories(tw2_guest PUBLIC ${TW2_INCLUDES})
# Same optimisation level the port uses for these files: they are huge and -O3
# on them costs far more build time than it returns.
set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_OPTIONS "-O1")
target_link_libraries(tw2_guest PUBLIC rex::runtime)

# --- the port sources that are needed on a host ---------------------------
# tw2_guest_probes.cpp defines the tw2probe_* wrappers the generated call sites were
# repointed at, so the guest cannot link without it. It writes through Tw2Log, which
# the port implements in src/tw2_log.cpp for Android: that file walks the arm64
# mcontext_t for a fault address and needs the app's private directory, so the host
# gets tw2_log_host.cpp instead, the same API over stderr.
add_library(tw2_port_host STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/tw2_log_host.cpp
  ${PORT_ROOT}/src/tw2_guest_probes.cpp
  # The guest calls functions this image has no recompiled body for, and the phone build
  # registers stubs for them in the dispatcher at boot. Without that, the call site holds a
  # link-time address with nothing behind it, which is the SIGSEGV the harness now reports.
  ${PORT_ROOT}/src/tw2_missing_funcs.cpp
)
target_include_directories(tw2_port_host PUBLIC ${TW2_INCLUDES})
target_link_libraries(tw2_port_host PUBLIC rex::runtime)

add_executable(tw2_harness ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp)
# The Android library is linked without --no-undefined, so a guest function that the
# generated table names but that no object defines is resolved at run time by the
# port's missing-function registration. An executable refuses that by default, so it
# gets the same tolerance; --warn-unresolved-symbols keeps them visible in the log.
target_link_options(tw2_harness PRIVATE
  -Wl,--unresolved-symbols=ignore-all
  -Wl,--warn-unresolved-symbols)
target_include_directories(tw2_harness PRIVATE ${TW2_INCLUDES})
target_link_libraries(tw2_harness PRIVATE tw2_port_host tw2_guest rex::runtime)
