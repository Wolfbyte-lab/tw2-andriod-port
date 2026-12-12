#!/usr/bin/env python3
"""Let the host harness build the pinned ReXGlue SDK on the CI image.

Two things block it there, both measured on the runner:

1. The SDK refuses to configure without Clang, and Clang 18 has no std::expected
   through any libstdc++ it is pointed at (probe: DEFAULT-FAIL, GCCDIR-FAIL), while
   g++-14 has it (GXX14-OK). The SDK's result type is built on std::expected, so the
   runtime cannot compile there with Clang.

1b. GCC keeps -fno-char8_t (it has the flag too, and the SDK's u8 literals are compared
   against const char*), so only -ffp-model=strict is guarded.

2. The FFmpeg slice the SDK vendors fails at libavcodec/x86/mathops.h with "operand
   type mismatch for `shr'": its x86 inline asm takes a register operand for a 32-bit
   shift on this toolchain. The two functions are an arithmetic shift and a logical
   shift, so plain C does the same job without the asm.

This patch is applied only by the harness workflow, after its own clone, and the SDK's
Clang-only check becomes a warning only when TW2_HARNESS_ALLOW_GCC is set. The Android
build never runs it and never sees the difference.

Idempotent: each edit checks whether the new text is already there.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "upstream/rexglue-sdk")
CMAKE = ROOT / "CMakeLists.txt"
MATHOPS = ROOT / "thirdparty/FFmpeg/libavcodec/x86/mathops.h"

ENFORCE_OLD = """if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
    message(FATAL_ERROR "ReXGlue requires the Clang compiler (LLVM Clang or AppleClang). Please set CMAKE_CXX_COMPILER to clang++")
endif()"""

ENFORCE_NEW = """if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
    if(TW2_HARNESS_ALLOW_GCC)
        message(WARNING "ReXGlue normally requires Clang; TW2_HARNESS_ALLOW_GCC is set, so building with ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
    else()
        message(FATAL_ERROR "ReXGlue requires the Clang compiler (LLVM Clang or AppleClang). Please set CMAKE_CXX_COMPILER to clang++")
    endif()
endif()"""

FLAGS_OLD = """    -fno-strict-aliasing
    -ffp-model=strict
    $<$<CONFIG:DEBUG>:-g>
    $<$<CONFIG:DEBUG>:-O0>
    $<$<CONFIG:RELEASE>:-O3>
    $<$<CONFIG:RELEASE>:-DNDEBUG>
    -fno-char8_t
)"""

FLAGS_NEW = """    -fno-strict-aliasing
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-ffp-model=strict>
    $<$<CONFIG:DEBUG>:-g>
    $<$<CONFIG:DEBUG>:-O0>
    $<$<CONFIG:RELEASE>:-O3>
    $<$<CONFIG:RELEASE>:-DNDEBUG>
    -fno-char8_t
)"""

# Matched with a regex on the function signature and body, because the asm strings in
# the file carry literal backslash escapes that are easy to get wrong when quoting.
SSR_RE = re.compile(
    r"static inline\s+int32_t NEG_SSR32\(\s*int32_t a, int8_t s\)\s*\{.*?\n\}",
    re.S,
)
SSR_NEW = (
    "static inline int32_t NEG_SSR32(int32_t a, int8_t s) {\n"
    "    return a >> ((uint8_t)(-s) & 31);\n"
    "}"
)
USR_RE = re.compile(
    r"static inline uint32_t NEG_USR32\(uint32_t a, int8_t s\)\s*\{.*?\n\}",
    re.S,
)
USR_NEW = (
    "static inline uint32_t NEG_USR32(uint32_t a, int8_t s) {\n"
    "    return a >> ((uint8_t)(-s) & 31);\n"
    "}"
)


def patch_cmake() -> int:
    text = CMAKE.read_text()
    changed = 0
    if ENFORCE_NEW not in text:
        if ENFORCE_OLD in text:
            text = text.replace(ENFORCE_OLD, ENFORCE_NEW)
            changed += 1
        else:
            print("harness_allow_gcc: the Clang enforcement block did not match")
    if FLAGS_NEW not in text:
        if FLAGS_OLD in text:
            text = text.replace(FLAGS_OLD, FLAGS_NEW)
            changed += 1
        else:
            print("harness_allow_gcc: the compile-options block did not match")
    if changed:
        CMAKE.write_text(text)
    return changed


def patch_mathops() -> int:
    if not MATHOPS.exists():
        print(f"harness_allow_gcc: {MATHOPS} is not present, skipping")
        return 0
    text = MATHOPS.read_text()
    changed = 0
    for pattern, replacement, name in (
        (SSR_RE, SSR_NEW, "NEG_SSR32"),
        (USR_RE, USR_NEW, "NEG_USR32"),
    ):
        if replacement in text:
            continue
        new_text, count = pattern.subn(replacement, text, count=1)
        if count == 0:
            print(f"harness_allow_gcc: {name} did not match")
            continue
        text = new_text
        changed += 1
    if changed:
        MATHOPS.write_text(text)
    return changed


def main() -> int:
    cmake = patch_cmake()
    mathops = patch_mathops()
    print(f"harness_allow_gcc: {cmake} edit(s) to CMakeLists.txt, {mathops} to mathops.h")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
