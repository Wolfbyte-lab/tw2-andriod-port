# Tier 1 synthetic menu-composition repro (lavapipe). Plume only: no SDK,
# no generated_src, no game data. See break-wall-host-harness.md spec.
cmake_minimum_required(VERSION 3.25)
project(tw2_menu_repro LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

get_filename_component(PORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")

# name, source, stage, extra defines
set(REPRO_SHADERS
  "menu_vs|menu_vs.glsl|vert|"
  "menu_ps_a|menu_ps.glsl|frag|-DATLAS_A"
  "menu_ps_b|menu_ps.glsl|frag|-DATLAS_B"
  "atlas_debug_ps|atlas_debug_ps.glsl|frag|"
)
set(GENERATED_HEADERS "")
foreach(entry IN LISTS REPRO_SHADERS)
  string(REPLACE "|" ";" parts "${entry}")
  list(GET parts 0 name)
  list(GET parts 1 src)
  list(GET parts 2 stage)
  list(GET parts 3 defs)
  set(spv "${GEN_DIR}/${name}.spv")
  set(hdr "${GEN_DIR}/${name}.spirv.h")
  add_custom_command(
    OUTPUT "${hdr}"
    COMMAND "${GLSLANG_VALIDATOR}" -V --target-env vulkan1.1 -S ${stage} ${defs}
            "${SHADER_DIR}/${src}" -o "${spv}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_spirv.py"
            "${spv}" "${hdr}" "g_${name}_spirv"
    DEPENDS "${SHADER_DIR}/${src}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_spirv.py"
    COMMENT "glslang ${name}"
    VERBATIM)
  list(APPEND GENERATED_HEADERS "${hdr}")
endforeach()

add_library(tw2_plume_repro STATIC
  ${PORT_ROOT}/renut_plume/plume_vulkan.cpp
  ${PORT_ROOT}/renut_plume/plume_vulkan_tw2de_ext.cpp)
target_include_directories(tw2_plume_repro PUBLIC
  ${PORT_ROOT}/renut_plume
  # volk.h + volk.c live here; renut_plume/contrib/volk has the header only.
  ${PORT_ROOT}/renut_thirdparty/include/volk
  ${PORT_ROOT}/renut_plume/contrib/Vulkan-Headers/include
  # contrib Vulkan-Headers lacks the platform headers (vulkan_xlib.h);
  # the system libvulkan-dev copy fills that gap.
  /usr/include/vulkan
  ${PORT_ROOT}/renut_plume/contrib/VulkanMemoryAllocator/include)
target_link_libraries(tw2_plume_repro PUBLIC ${CMAKE_DL_LIBS} X11)

add_executable(menu_repro ${CMAKE_CURRENT_SOURCE_DIR}/../menu_repro.cpp ${GENERATED_HEADERS})
target_include_directories(menu_repro PRIVATE ${PORT_ROOT} ${PORT_ROOT}/renut_engine "${GEN_DIR}")
target_link_libraries(menu_repro PRIVATE tw2_plume_repro)
