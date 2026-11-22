cmake_minimum_required(VERSION 3.25)
project(witcher2_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# تفعيل تعليمات معالج Snapdragon 860 (ARMv8.2-A + FP16 + DotProd)
add_compile_options(-march=armv8.2-a+fp16+dotprod)

file(GLOB_RECURSE RECOMP_SOURCES "generated_src/*.cpp")

add_library(witcher2_port SHARED
    ${RECOMP_SOURCES}
    src/android_bridge.cpp
    src/xex_loader.cpp
    src/vk_renderer.cpp
    src/tw2_vfs.cpp
    src/tw2_hle_runtime.cpp
)

set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_FLAGS "-O1 -g0")
set_source_files_properties(
    src/android_bridge.cpp
    src/xex_loader.cpp
    src/vk_renderer.cpp
    src/tw2_vfs.cpp
    src/tw2_hle_runtime.cpp
    PROPERTIES COMPILE_FLAGS "-O3"
)

target_compile_definitions(witcher2_port PRIVATE
    REXGLUE_PLATFORM_ANDROID=1
    VK_USE_PLATFORM_ANDROID_KHR=1
)

target_include_directories(witcher2_port PRIVATE
    src
    generated_src
    upstream/witcher2nx/app
    upstream/witcher2nx/app/src
    upstream/witcher2nx/sdk
    upstream/witcher2nx/sdk/include
    upstream/witcher2nx/sdk/src
    upstream/witcher2nx/sdk/thirdparty
    upstream/witcher2nx/sdk/thirdparty/cli11/include
    upstream/witcher2nx/sdk/thirdparty/fmt/include
    upstream/witcher2nx/sdk/thirdparty/simde
    upstream/witcher2nx/sdk/thirdparty/simde/simde
    upstream/witcher2nx/sdk/thirdparty/spdlog/include
    upstream/witcher2nx/sdk/thirdparty/disruptorplus/include
    upstream/witcher2nx/sdk/thirdparty/utfcpp/source
    upstream/witcher2nx/sdk/thirdparty/xxhash
    upstream/witcher2nx/sdk/thirdparty/tomlplusplus/include
)

find_library(ANDROID_LIB android)
find_library(LOG_LIB log)
find_library(VULKAN_LIB vulkan)

target_link_libraries(witcher2_port
    ${ANDROID_LIB}
    ${LOG_LIB}
    ${VULKAN_LIB}
)
