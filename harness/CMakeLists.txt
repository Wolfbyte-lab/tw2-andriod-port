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
# The phone links the SDK as a static archive, and its import overrides sit on the dispatch
# path that a static link gives you: the guest's import calls resolve through the generated
# function table, which the port repoints. Linked as a shared library the same calls resolve
# straight to the SDK and the overrides never run, which is what the harness showed when it
# reported the SDK's own "STUB" line for an import the port had repointed. Build the SDK the
# way the phone builds it, so the instrument can see the layer it is supposed to test.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(REXGLUE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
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
  ${PORT_ROOT}/renut_plume
  ${PORT_ROOT}/renut_plume/contrib/volk
  ${PORT_ROOT}/renut_plume/contrib/Vulkan-Headers/include
  ${PORT_ROOT}/renut_plume/contrib/VulkanMemoryAllocator/include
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
# An OBJECT library, not a static one, and that difference is the whole bug this harness
# chased for a day. rexglue emits each guest function as a WEAK symbol, and the guest's
# function-address table holds WEAK references to them. A linker does not pull an archive
# member in to satisfy a weak reference, so as a static library the table's slots stayed
# unresolved (an undefined symbol's address in a PIE is the load base plus zero, which is
# the page-aligned SIGSEGV), while the phone build never saw it because it compiles the
# same sources straight into the shared library. Object files have no such rule.
add_library(tw2_guest OBJECT ${RECOMP_SOURCES})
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
  # link-time address with nothing behind it.
  ${PORT_ROOT}/src/tw2_missing_funcs.cpp
  # The phone build's answer to an indirect call at an address the codegen never compiled:
  # the guard catches it and the interpreter runs the thunk. The harness ran the guest to a
  # pure virtual call trap without them, because the generated macro aborts instead.
  ${PORT_ROOT}/src/tw2_indirect_guard.cpp
  ${PORT_ROOT}/src/tw2_uncompiled_call.cpp
  ${PORT_ROOT}/src/tw2_guest_function_starts.cpp
  # tw2_guest_pc.cpp is deliberately not here: it reads the arm64 mcontext_t to sample the
  # guest's PC, and the harness has its own sampler over lr. Nothing else needs its symbols.
  # The 44 kernel imports the linked archive stubs out, implemented in this repo. The phone
  # build repoints the guest function table at these; the harness applies the same patch.
  ${PORT_ROOT}/src/tw2_import_overrides.cpp
)
target_include_directories(tw2_port_host PUBLIC ${TW2_INCLUDES})
target_link_libraries(tw2_port_host PUBLIC rex::runtime)

# tw2de (2026-12-22): plume's Vulkan backend, for the renderer self-test. The harness never compiled it - the link
# stubbed plume::CreateVulkanInterface and the self-test aborted on the stub - so this is the smallest piece that makes
# the harness able to create a device and draw. volk loads the Vulkan loader at run time, so nothing links libvulkan.
add_library(tw2_plume_host STATIC
  ${PORT_ROOT}/renut_plume/plume_vulkan.cpp
  ${PORT_ROOT}/renut_plume/plume_vulkan_tw2de_ext.cpp)
target_include_directories(tw2_plume_host PUBLIC ${TW2_INCLUDES})
target_link_libraries(tw2_plume_host PUBLIC rex::runtime ${CMAKE_DL_LIBS})

# Tolerating undefined symbols in the harness link turned a missing guest body into a
# jump to offset 0 of the image (an undefined symbol's address in a PIE is the load
# base plus zero), which is the SIGSEGV this harness kept hitting. The first pass of
# the CI build still links this way to produce the object files; tools/gen_guest_stubs.py
# then writes real definitions for every undefined guest function and the second pass
# links with this switch off.
option(TW2_HARNESS_IGNORE_UNDEFINED "Link tolerating undefined symbols (first pass only)" OFF)

enable_language(ASM)
set(TW2_STUB_ASM "${CMAKE_BINARY_DIR}/missing_stubs.S")
set(TW2_STUB_SOURCES "")
if(EXISTS "${TW2_STUB_ASM}")
  set(TW2_STUB_SOURCES "${TW2_STUB_ASM}")
  message(STATUS "tw2_harness: linking generated stubs from ${TW2_STUB_ASM}")
else()
  message(STATUS "tw2_harness: no generated stubs yet")
endif()

add_executable(tw2_harness ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/render_selftest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/tw2_import_interpose.cpp
  ${TW2_STUB_SOURCES})
# --no-demangle so the undefined-reference lines carry the exact symbol names the stub
# generator has to define; a demangled "foo(PPCContext&, unsigned char*)" is not a symbol.
target_link_options(tw2_harness PRIVATE -Wl,--no-demangle)
if(TW2_HARNESS_IGNORE_UNDEFINED)
  target_link_options(tw2_harness PRIVATE
    -Wl,--unresolved-symbols=ignore-all
    -Wl,--warn-unresolved-symbols)
endif()
target_include_directories(tw2_harness PRIVATE ${TW2_INCLUDES})
target_link_libraries(tw2_harness PRIVATE tw2_port_host tw2_plume_host tw2_guest rex::runtime)
