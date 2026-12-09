#!/usr/bin/env python3
"""Route an indirect call to an unregistered guest address through our own handler.

Codegen writes REX_CALL_INDIRECT_FUNC into generated_src/tw2_android_pch.h. When the target is not in
the module's dispatch table the macro falls back to rex::runtime::ResolveIndirectFunction, which returns
InvalidFunctionTrap: the process aborts and the log says only the target. v70 died that way on
0x48F20C4D, which is not a code address at all.

This repoints that one line at rex::runtime::Tw2ResolveIndirectMiss (src/tw2_indirect_guard.cpp), which
logs the call site, the argument registers and the object's first words, then skips the call so the title
keeps running. Runs after codegen or the generated-src cache restore, before the native build.

Idempotent. Fails if the macro is not in the generated header, because that means the codegen template
changed and the guard would silently not apply.
"""

import pathlib
import sys

OLD = "      rex_indirect_func_ = rex::runtime::ResolveIndirectFunction(rex_indirect_target_);    \\"
NEW = (
    "      rex_indirect_func_ = rex::runtime::Tw2ResolveIndirectMiss(rex_indirect_target_, ctx, base); \\"
)

DECL = (
    "namespace rex::runtime {\n"
    "// tw2de: implemented in src/tw2_indirect_guard.cpp\n"
    "::PPCFunc* Tw2ResolveIndirectMiss(uint32_t target, PPCContext& ctx, uint8_t* base);\n"
    "}  // namespace rex::runtime\n\n"
)
ANCHOR = "#define REX_CALL_INDIRECT_FUNC(x)"


def main(argv):
    root = pathlib.Path(argv[1] if len(argv) > 1 else "generated_src")
    header = root / "tw2_android_pch.h"
    if not header.is_file():
        print(f"error: {header} is missing; codegen did not produce it", file=sys.stderr)
        return 1

    text = header.read_text(encoding="utf-8", errors="surrogateescape")

    if "Tw2ResolveIndirectMiss" in text:
        print(f"already patched {header}")
        return 0

    if OLD not in text:
        print(
            "error: the indirect-call fallback line is not in "
            f"{header}; the codegen template changed, update this patch",
            file=sys.stderr,
        )
        return 1

    if ANCHOR not in text:
        print(f"error: {ANCHOR} not found in {header}", file=sys.stderr)
        return 1

    text = text.replace(ANCHOR, DECL + ANCHOR, 1)
    text = text.replace(OLD, NEW, 1)
    header.write_text(text, encoding="utf-8", errors="surrogateescape")
    print(f"patched {header}: unregistered indirect calls go through rex::runtime::Tw2ResolveIndirectMiss")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
