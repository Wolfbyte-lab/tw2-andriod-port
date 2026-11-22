cmake_minimum_required(VERSION 3.22)
project(witcher2_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# تحسينات معالج Snapdragon 860 (Cortex-A76 / ARMv8.2-A)
add_compile_options(-O3 -march=armv8.2-a+fp16+dotprod -ffast-math)

file(GLOB_RECURSE RECOMP_SOURCES "generated_src/*.cpp")

add_library(witcher2_port SHARED
    ${RECOMP_SOURCES}
    src/android_bridge.cpp
    src/xex_loader.cpp
    src/vk_renderer.cpp
)

target_include_directories(witcher2_port PRIVATE
    src
    generated_src
    tools/rexglue/include
)

find_library(ANDROID_LIB android)
find_library(LOG_LIB log)
find_library(VULKAN_LIB vulkan)

target_link_libraries(witcher2_port
    ${ANDROID_LIB}
    ${LOG_LIB}
    ${VULKAN_LIB}
)
