#!/usr/bin/env python3
"""Let the host harness build the pinned ReXGlue SDK with GCC.

Why: the SDK refuses to configure without Clang, and on the CI image Clang 18 has no
std::expected through any libstdc++ it is pointed at, while g++-14 has it (measured on
the runner: DEFAULT-FAIL, GCCDIR-FAIL, GXX14-OK). The SDK's result type is built on
std::expected, so the runtime cannot compile there with Clang.

This patch is applied only by the harness workflow, after the clone, and only when
TW2_HARNESS_ALLOW_GCC is set at configure time. The Android build never runs it and
never sees the difference: it clones its own tree and applies its own patches.

Two edits, both idempotent:
  1. the Clang-only enforcement becomes a warning when TW2_HARNESS_ALLOW_GCC is on;
  2. the two Clang-only flags in the global compile options are guarded by compiler id,
     because GCC rejects -ffp-model=strict and -fno-char8_t.
"""
import pathlib
import sys

ROOT = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "upstream/rexglue-sdk")
CMAKE = ROOT / "CMakeLists.txt"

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
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fno-char8_t>
)"""




# --- FFmpeg's x86 inline asm ------------------------------------------------
# The SDK vendors a slice of FFmpeg and builds it for the runtime. Its x86 mathops
# use "shrl %1, %0" with a register operand, which this toolchain rejects
# ("operand type mismatch for `shr'") at libavcodec/x86/mathops.h:125. The two
# functions are a signed and an unsigned arithmetic shift; the C forms below are the
# same operations and remove the asm entirely.
MATHOPS = ROOT / "thirdparty/FFmpeg/libavcodec/x86/mathops.h"

SSR_OLD = """static inline  int32_t NEG_SSR32( int32_t a, int8_t s){
    __asm__ ("sarl %1, %0\n\t"
         : "+r" (a)
         : "ic" ((uint8_t)(-s))
    );
    return a;
}"""
SSR_NEW = """static inline int32_t NEG_SSR32(int32_t a, int8_t s){
    return a >> ((uint8_t)(-s) & 31);
}"""
USR_OLD = """static inline uint32_t NEG_USR32(uint32_t a, int8_t s){
    __asm__ ("shrl %1, %0\n\t"
         : "+r" (a)
         : "ic" ((uint8_t)(-s))
    );
    return a;
}"""
USR_NEW = """static inline uint32_t NEG_USR32(uint32_t a, int8_t s){
    return a >> ((uint8_t)(-s) & 31);
}"""


def patch_mathops() -> int:
    if not MATHOPS.exists():
        print(f"harness_allow_gcc: {MATHOPS} not present, skipping")
        return 0
    text = MATHOPS.read_text()
    changed = 0
    for old, new in ((SSR_OLD, SSR_NEW), (USR_OLD, USR_NEW)):
        if new in text:
            continue
        if old in text:
            text = text.replace(old, new)
            changed += 1
        else:
            print("harness_allow_gcc: a mathops block did not match")
    if changed:
        MATHOPS.write_text(text)
    return changed

def main() -> int:
    text = CMAKE.read_text()
    changed = 0
    if ENFORCE_NEW not in text:
        if ENFORCE_OLD not in text:
            print("enforcement block not found; nothing to do there")
        else:
            text = text.replace(ENFORCE_OLD, ENFORCE_NEW)
            changed += 1
    if FLAGS_NEW not in text:
        if FLAGS_OLD not in text:
            print("compile-options block not found; nothing to do there")
        else:
            text = text.replace(FLAGS_OLD, FLAGS_NEW)
            changed += 1
    if changed:
        CMAKE.write_text(text)
    mathops = patch_mathops()
    print(f"harness_allow_gcc: {changed} edit(s) to {CMAKE}, {mathops} to mathops.h")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
