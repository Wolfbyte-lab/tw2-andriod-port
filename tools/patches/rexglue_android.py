#!/usr/bin/env python3
"""Apply the SDK header patches rexglue 0.10.0 needs to build for Android.

CI clones rexglue-sdk at the pinned v0.10.0 commit, and that tree assumes an
Apple-or-everything-else split in one place:

  include/rex/chrono/chrono.h guards its own std::chrono::clock_time_conversion
  fallback with "#ifdef __APPLE__", because Apple's libc++ does not provide one.
  The Android NDK's libc++ does not provide one either, so on Android the two
  explicit specializations below the guard fail with "explicit specialization of
  undeclared template struct 'clock_time_conversion'".

Adding __ANDROID__ to that guard is the whole fix. Idempotent: run it as often as
you like, on a fresh clone or on a restored cache.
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


def main() -> int:
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "upstream/rexglue-sdk")
    header = root / "include/rex/chrono/chrono.h"
    if not header.is_file():
        print(f"patch: {header} not found", file=sys.stderr)
        return 1
    print(f"patch: {header}: {patch(header)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
