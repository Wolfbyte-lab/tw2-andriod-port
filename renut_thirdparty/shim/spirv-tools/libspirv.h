// tw2de (2026-12-09, Android port): SPIRV-Tools is not vendored in this tree. The SDK loads it at run
// time through dlopen and disables SPIR-V validation when it is absent (see spirv_tools_context.cpp:
// "No Vulkan SDK found; SPIR-V validation is disabled"), so only the types and the four entry points
// it resolves by name are needed at compile time. This header declares exactly those.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum spv_result_t {
  SPV_SUCCESS = 0,
  SPV_UNSUPPORTED = 1,
  SPV_ERROR_INTERNAL = -2,
} spv_result_t;

// The values are SPIRV-Tools' own, so a real libspirv loaded at run time sees the argument it expects.
typedef enum spv_target_env {
  SPV_ENV_UNIVERSAL_1_0 = 0,
  SPV_ENV_UNIVERSAL_1_1 = 1,
  SPV_ENV_UNIVERSAL_1_2 = 2,
  SPV_ENV_UNIVERSAL_1_3 = 3,
  SPV_ENV_UNIVERSAL_1_4 = 4,
  SPV_ENV_UNIVERSAL_1_5 = 5,
  SPV_ENV_UNIVERSAL_1_6 = 6,
  SPV_ENV_VULKAN_1_0 = 7,
  SPV_ENV_VULKAN_1_1 = 8,
  SPV_ENV_VULKAN_1_1_SPIRV_1_4 = 9,
  SPV_ENV_VULKAN_1_2 = 10,
  SPV_ENV_VULKAN_1_3 = 11,
  SPV_ENV_VULKAN_1_4 = 12,
} spv_target_env;

typedef struct spv_context_t* spv_context;

typedef struct spv_diagnostic_t {
  void* position[4];
  char* error;
}* spv_diagnostic;

extern "C" {
spv_context spvContextCreate(spv_target_env env);
void spvContextDestroy(spv_context context);
spv_result_t spvValidateBinary(spv_context context, const uint32_t* words, size_t num_words,
                               spv_diagnostic* diagnostic);
void spvDiagnosticDestroy(spv_diagnostic diagnostic);
}
