cmake_minimum_required(VERSION 3.22)
project(witcher2_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# تفعيل تحسينات معالج Snapdragon 860 (ARMv8.2-A) مع تحسين سرعة تجميع الكود المُعاد توليده
add_compile_options(-march=armv8.2-a+fp16+dotprod)

file(GLOB_RECURSE RECOMP_SOURCES "generated_src/*.cpp")
file(GLOB_RECURSE UPSTREAM_PATCHES
    "upstream/witcher2nx/src/*.cpp"
    "upstream/witcher2nx/src/*.c"
)
# استبعاد نقطة دخول Switch الأصلية واستبدالها بجسر أندرويد
list(FILTER UPSTREAM_PATCHES EXCLUDE REGEX ".*(main|switch|nx_main)\\.cpp$")

# تجميع ملفات وقت التشغيل (Runtime) من ReXGlue SDK
file(GLOB_RECURSE REX_RUNTIME_SOURCES
    "tools/rexglue-sdk/src/core/*.cpp"
    "tools/rexglue-sdk/src/kernel/*.cpp"
    "tools/rexglue-sdk/src/ppc/*.cpp"
    "tools/rexglue-sdk/src/filesystem/*.cpp"
    "tools/rexglue-sdk/src/input/*.cpp"
)

add_library(witcher2_port SHARED
    ${RECOMP_SOURCES}
    ${UPSTREAM_PATCHES}
    ${REX_RUNTIME_SOURCES}
    src/android_bridge.cpp
)

# استخدام -O2 للكود المُولّد لتفادي استهلاك الذاكرة أثناء التجميع مع الحفاظ على سرعة ARM64
set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_FLAGS "-O2")
set_source_files_properties(src/android_bridge.cpp PROPERTIES COMPILE_FLAGS "-O3")

target_compile_definitions(witcher2_port PRIVATE
    REXGLUE_PLATFORM_ANDROID=1
    REXGLUE_ENABLE_VULKAN=1
    VK_USE_PLATFORM_ANDROID_KHR=1
)

target_include_directories(witcher2_port PRIVATE
    src
    generated_src
    upstream/witcher2nx/src
    upstream/witcher2nx/include
    tools/rexglue-sdk/include
    tools/rexglue-sdk/src
    tools/rexglue-sdk/thirdparty
    tools/rexglue-sdk/thirdparty/fmt/include
    tools/rexglue-sdk/thirdparty/xxhash
    tools/rexglue-sdk/thirdparty/simde
)

find_library(ANDROID_LIB android)
find_library(LOG_LIB log)
find_library(VULKAN_LIB vulkan)

target_link_libraries(witcher2_port
    ${ANDROID_LIB}
    ${LOG_LIB}
    ${VULKAN_LIB}
)
