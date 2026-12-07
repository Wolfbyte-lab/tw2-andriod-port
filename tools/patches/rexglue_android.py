#!/usr/bin/env python3
"""Apply the SDK source patches rexglue 0.10.0 needs to build for Android.

CI clones rexglue-sdk at the pinned v0.10.0 commit, and that tree assumes an
Apple-or-everything-else split in one place, and a pre-char8_t libc++ in another:

  include/rex/chrono/chrono.h guards its own std::chrono::clock_time_conversion
  fallback with "#ifdef __APPLE__", because Apple's libc++ does not provide one.
  The Android NDK's libc++ does not provide one either, so on Android the two
  explicit specializations below the guard fail with "explicit specialization of
  undeclared template struct 'clock_time_conversion'".

  src/kernel/xboxkrnl/xboxkrnl_ob.cpp compares a path against a u8 string
  literal. With the NDK's C++20 libc++ that is const char8_t[5] and does not
  convert to std::string_view ("no viable conversion"); dropping the u8 prefix
  on that ASCII literal is the whole fix.

Both are idempotent: run it as often as you like, on a fresh clone or on a
restored cache. The second one only matters because the port now compiles that
file for Android: the prebuilt librexruntime.a leaves the Nt*/Ob* exports out.
"""
import pathlib
import sys

OLD = (
    "#ifdef __APPLE__\n"
    "// Apple libc++ does not expose clock_time_conversion or clock_cast."
)
NEW = (
    "#if defined(__APPLE__) || defined(__ANDROID__)\n"
    "// Apple and Android NDK libc++ do not expose clock_time_conversion or clock_cast."
)


def patch(path: pathlib.Path) -> str:
    text = path.read_text(encoding="utf-8")
    if NEW in text:
        return "already applied"
    if OLD not in text:
        raise SystemExit(f"{path}: expected block not found; the SDK moved, re-check the patch")
    path.write_text(text.replace(OLD, NEW, 1), encoding="utf-8")
    return "applied"


def patch_ob_u8(path: pathlib.Path) -> str:
    """Drop the u8 prefix on one string literal in xboxkrnl_ob.cpp.

    The SDK writes utf8_starts_with(path, u8"\\\\??\\\\"); with the NDK's libc++
    (char8_t since C++20) that literal is const char8_t[5] and cannot convert to
    std::string_view, which is a hard error rather than a warning. The literal is
    plain ASCII, so dropping the prefix changes nothing about its meaning.
    """
    old = 'utf8_starts_with(path, u8"\\\\??\\\\")'
    new = 'utf8_starts_with(path, "\\\\??\\\\")'
    text = path.read_text(encoding="utf-8")
    if new in text:
        return "already applied"
    if old not in text:
        raise SystemExit(f"{path}: expected u8 literal not found; the SDK moved, re-check the patch")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")
    return "applied"


def main() -> int:
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "upstream/rexglue-sdk")
    header = root / "include/rex/chrono/chrono.h"
    ob = root / "src/kernel/xboxkrnl/xboxkrnl_ob.cpp"
    for path in (header, ob):
        if not path.is_file():
            print(f"patch: {path} not found", file=sys.stderr)
            return 1
    print(f"patch: {header}: {patch(header)}")
    print(f"patch: {ob}: {patch_ob_u8(ob)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
