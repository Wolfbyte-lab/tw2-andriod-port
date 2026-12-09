#!/usr/bin/env python3
"""Resolve a conditional branch whose target the codegen already knows.

CI clones rexglue-sdk at the pinned v0.10.1 commit and builds the host codegen
tool from it. In `emit_conditional_branch`, a branch that classifies as a jump to
another function is emitted as a conditional tail call only when the branch site
already has a pre-resolved CallTarget. When it does not - which is the normal case
for a plain `b`/`bc` that happens to land in another function - the tool emits
`REX_FATAL("Unresolved branch from ...")`, and REX_FATAL logs at critical and
calls abort(). On the device that is a hard stop the first time the guest takes
that branch: v60 aborted on 0x82869554 -> 0x828694D8 that way, with 58 of those
traps in the shipped library.

The graph already knows the target function in that case, so resolve it here and
emit the same conditional tail call the pre-resolved path emits. Imports go
through the same __imp__ name mangling the other import paths use.

What this does not fix: a target that is not a function entry at all, i.e. a
branch into the middle of another function's decoded block. Those still hit the
REX_FATAL below, and they need the analyzer, not this builder.

Idempotent: run it as often as you like, on a fresh clone or a restored cache.
"""
import pathlib
import sys

OLD = (
    "      } else {\n"
    '        REXCODEGEN_ERROR("Unresolved conditional branch to 0x{:08X} from 0x{:08X} (no CallTarget)",\n'
    "                         target, base);\n"
)

NEW = (
    "      } else if (const FunctionNode* direct = graph().getFunction(target)) {\n"
    "        // No pre-resolved CallTarget for this site, but the graph already knows a function at the\n"
    "        // target. Emit the conditional tail call instead of a fatal: that is what a conditional\n"
    "        // branch into another function means, and REX_FATAL would abort the guest on the first\n"
    "        // taken branch.\n"
    "        if (graph().isImport(target)) {\n"
    '          std::string func_name = "__imp__" + direct->name();\n'
    "          std::replace(func_name.begin(), func_name.end(), '@', '_');\n"
    "          std::replace(func_name.begin(), func_name.end(), '.', '_');\n"
    "          emitCtx.reference(func_name);\n"
    '          println("\\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);\n'
    '          println("\\t\\t{}(ctx, base);", func_name);\n'
    '          println("\\t\\treturn;");\n'
    '          println("\\t}}");\n'
    "        } else {\n"
    "          emitCtx.reference(direct->name());\n"
    '          println("\\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);\n'
    '          println("\\t\\t{}(ctx, base);", direct->name());\n'
    '          println("\\t\\treturn;");\n'
    '          println("\\t}}");\n'
    "        }\n"
    "      } else {\n"
    '        REXCODEGEN_ERROR("Unresolved conditional branch to 0x{:08X} from 0x{:08X} (no CallTarget)",\n'
    "                         target, base);\n"
)


def patch(path: pathlib.Path) -> str:
    text = path.read_text(encoding="utf-8")
    if NEW in text:
        return "already applied"
    if OLD not in text:
        raise SystemExit(f"{path}: expected block not found; the SDK moved, re-check the patch")
    path.write_text(text.replace(OLD, NEW, 1), encoding="utf-8")
    return "patched"


def main(argv: list[str]) -> int:
    root = pathlib.Path(argv[1] if len(argv) > 1 else "upstream/rexglue-sdk")
    target = root / "src/codegen/builders/context.cpp"
    if not target.is_file():
        raise SystemExit(f"{target}: not found")
    print(f"{target}: {patch(target)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
