#!/usr/bin/env python3
"""Make a guest trap say where it happened and what the registers point at.

Codegen writes ppc_trap into generated_src/tw2_android_pch.h. For a tw/td trap (types 0 and 22) its whole body is
one warning line with the type: no address, no registers, nothing the guest was holding. The 03:07 run ends on four of
those on the render thread and the log cannot say what they were.

This adds one call to a port function that prints the trap site and the guest strings the argument registers point at,
which is where the CRT keeps the text of an assert. It runs after codegen or the generated-src cache restore, before
the native build, and is idempotent. Fails if the trap handler is not in the header, because that means the template
changed and the extra line would silently not apply.
"""

import pathlib
import sys

OLD = """    case 0:
    case 22:
      REXCPU_WARN("tw/td trap hit (type {})", trap_type);
      break;"""

NEW = """    case 0:
    case 22:
      REXCPU_WARN("tw/td trap hit (type {})", trap_type);
      // tw2de (2026-12-16): the fourth argument is this function's own caller, the generated code that trapped. Read
      // inside Tw2ReportTrap it would name ppc_trap instead, which is a constant offset on every trap.
      Tw2ReportTrap(ctx, base, trap_type, __builtin_return_address(0));
      break;"""

# The first version of this patch passed three arguments, and the site it printed was inside ppc_trap itself. Upgrade
# that form when it is already there.
OLD_CALL = "Tw2ReportTrap(ctx, base, trap_type);"
NEW_CALL = "Tw2ReportTrap(ctx, base, trap_type, __builtin_return_address(0));"

DECL = """// tw2de (2026-12-16): implemented in src/tw2_import_overrides.cpp. Prints the trap site and what the guest's
// argument registers point at, because the type alone names nothing.
extern "C" void Tw2ReportTrap(PPCContext& ctx, uint8_t* base, unsigned short trap_type, const void* site_address);

"""

ANCHOR = "inline void ppc_trap(PPCContext& ctx, u8* base, u16 trap_type) {"


def main(argv):
    root = pathlib.Path(argv[1] if len(argv) > 1 else "generated_src")
    header = root / "tw2_android_pch.h"
    if not header.is_file():
        print(f"error: {header} is missing; codegen did not produce it", file=sys.stderr)
        return 1
    text = header.read_text()
    if OLD_CALL in text:
        text = text.replace(OLD_CALL, NEW_CALL, 1)
        header.write_text(text)
        print("trap report: upgraded the call to carry ppc_trap's caller")
        return 0
    if "Tw2ReportTrap" in text:
        print("trap report: already applied")
        return 0
    if OLD not in text:
        print("error: the trap handler is not the shape this patch expects; the codegen template changed",
              file=sys.stderr)
        return 1
    if ANCHOR not in text:
        print(f"error: {ANCHOR!r} not found in {header}", file=sys.stderr)
        return 1
    text = text.replace(OLD, NEW, 1)
    text = text.replace(ANCHOR, DECL + ANCHOR, 1)
    header.write_text(text)
    print("trap report: added the call and the declaration")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
