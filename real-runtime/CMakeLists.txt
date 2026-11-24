cmake_minimum_required(VERSION 3.25)
project(tw2_owner_runtime LANGUAGES C CXX)
if(NOT ANDROID OR NOT ANDROID_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "Requires Android arm64-v8a")
endif()
set(TW2_REXSDK_DIR "" CACHE PATH "Pinned Android-patched SDK source")
set(TW2_OWNER_GENERATED_DIR "" CACHE PATH "Private exact-input generated output")
set(TW2_OWNER_OBJECT_DIR "" CACHE PATH "Private compiled Android objects")
if(NOT EXISTS "${TW2_OWNER_GENERATED_DIR}/tw2_probe_init.h")
  message(FATAL_ERROR "Exact-input generated output is required, never upload it")
endif()
add_subdirectory("${TW2_REXSDK_DIR}" rexglue-sdk)
file(GLOB OWNER_OBJECTS "${TW2_OWNER_OBJECT_DIR}/tw2_probe_recomp.*.cpp.o"
                        "${TW2_OWNER_OBJECT_DIR}/tw2_register_*.cpp.o")
list(APPEND OWNER_OBJECTS "${TW2_OWNER_OBJECT_DIR}/tw2_probe_init.cpp.o")
list(LENGTH OWNER_OBJECTS OWNER_OBJECT_COUNT)
if(NOT OWNER_OBJECT_COUNT EQUAL 331)
  message(FATAL_ERROR "Expected complete audited331-object set")
endif()
set_source_files_properties(${OWNER_OBJECTS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
add_library(tw2_owner_main SHARED main.cpp
  "${TW2_REXSDK_DIR}/src/ui/windowed_app_main_sdl.cpp"
  "${TW2_REXSDK_DIR}/src/ui/rex_app.cpp"
  "${TW2_REXSDK_DIR}/thirdparty/crypto/sha256.cpp" ${OWNER_OBJECTS})
target_compile_features(tw2_owner_main PRIVATE cxx_std_23)
target_compile_definitions(tw2_owner_main PRIVATE REXGLUE_BUILD_CONFIG="$<CONFIG>")
target_include_directories(tw2_owner_main PRIVATE "${TW2_OWNER_GENERATED_DIR}"
  "${TW2_REXSDK_DIR}/thirdparty/crypto")
target_link_libraries(tw2_owner_main PRIVATE rex::runtime SDL3::SDL3 android log)
target_link_options(tw2_owner_main PRIVATE "-Wl,--no-undefined")
# No custom PPCContext/HLE, no account/network API, no game assets bundled.
