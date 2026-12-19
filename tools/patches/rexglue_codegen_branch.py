#!/usr/bin/env python3
"""Make the codegen emit a branch it can actually generate, instead of aborting.

CI clones rexglue-sdk at the pinned v0.10.1 commit and builds the host codegen
tool from it. Two gaps in `emit_conditional_branch` turn a legal guest branch into
REX_FATAL, and REX_FATAL logs at critical and calls abort() - a hard stop the first
time the guest takes that branch. v60 died on 0x82869554 -> 0x828694D8 that way,
with 58 of those traps in the shipped library.

1. A branch that classifies as a call to another function is emitted as a
   conditional tail call only when the branch site already has a pre-resolved
   CallTarget. A plain b/bc that lands in another function has none, so it fell
   through to the fatal even though the graph knows the target function. v64 fixed
   this: resolve the target with graph().getFunction() and emit the same tail call
   the pre-resolved path emits, with the same __imp__ mangling for imports.

2. A branch whose target is a label inside the function being emitted is emitted as
   `goto loc_X` only when classifyTarget can find the caller's function. That lookup
   is a nearest-base search, so a stray entry point registered inside the body
   shadows the enclosing function, the search returns nothing, the target is
   classified Unknown, and a label that is printed a few lines further down in this
   very function becomes a fatal. v65 fixed this: when the target is a label of the
   function being emitted, emit the same local goto the InternalLabel path emits.

3. A tail branch or call reaches emit_function_call, which accepts only a call target the
   analyzer already resolved and aborts otherwise - even when the graph knows the function at the
   address. v66 died there: `b 0x828694C4` at the end of sub_828694D8 became
   REX_FATAL("Unresolved call from 0x82869578 to 0x828694C4") and aborted the guest thread. The
   same lookup as fix 1 is added here.

4. ldbrx is decoded but has no builder, so all 18 of its sites compiled to REX_UNIMPLEMENTED
   and the first one the guest reached threw std::runtime_error out of the guest thread, which is
   what killed v68 inside the kernel's own code. It gets the same shape as lwbrx, one word wider.

The fatal remains for a target that is neither a known function nor a label of this
function; those need the analyzer, not this builder.

Idempotent: run it as often as you like, on a fresh clone or a restored cache.
"""
import pathlib
import sys

FUNC_SIG = "void BuilderContext::emit_conditional_branch(bool not_, std::string_view cond) {"
MARKER = "// rex-patch: own-block goto"

NEW_FUNC = r'''void BuilderContext::emit_conditional_branch(bool not_, std::string_view cond) {
  uint32_t target = insn.operands[1];

  // Use classifyTarget for consistent branch classification
  // false = branch instruction (not a call), so own-base means loop back
  auto kind = graph().classifyTarget(target, base, false);

  // rex-patch: own-block goto. classifyTarget resolves the caller with a nearest-base
  // search, so an entry point registered inside this function's body shadows it, the
  // caller comes back null, and a target that is a label of this very function is
  // classified Unknown. The label is emitted below in this function, so the local goto
  // the InternalLabel path emits is the right code for it.
  auto goto_own_label = [&]() -> bool {
    if (!fn.isLabel(target)) {
      return false;
    }
    // tw2de (2026-12-19): an address can be both "inside this body" for the label map and a function of its own in
    // the graph. When it is, the generator emits the label in that other function and this body never gets it, so a
    // goto here does not compile (recomp.227.cpp: use of undeclared label 'loc_82D18C84'). Treat it as the function
    // it also is.
    if (graph().getFunction(target) != nullptr) {
      return false;
    }
    println("\tif ({}{}.{}) goto loc_{:08X};", not_ ? "!" : "", cr(insn.operands[0]), cond, target);
    return true;
  };

  auto emit_call_to = [&](const FunctionNode* direct) {
    if (graph().isImport(target)) {
      std::string func_name = "__imp__" + direct->name();
      std::replace(func_name.begin(), func_name.end(), '@', '_');
      std::replace(func_name.begin(), func_name.end(), '.', '_');
      emitCtx.reference(func_name);
      println("\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);
      println("\t\t{}(ctx, base);", func_name);
      println("\t\treturn;");
      println("\t}}");
    } else {
      emitCtx.reference(direct->name());
      println("\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);
      println("\t\t{}(ctx, base);", direct->name());
      println("\t\treturn;");
      println("\t}}");
    }
  };

  switch (kind) {
    case TargetKind::InternalLabel:
      // Target is within this function - local goto, unless the generator also emits a function there, in which
      // case the label belongs to that function and the branch has to become a call.
      if (const FunctionNode* direct = graph().getFunction(target)) {
        emit_call_to(direct);
      } else {
        println("\tif ({}{}.{}) goto loc_{:08X};", not_ ? "!" : "", cr(insn.operands[0]), cond,
                target);
      }
      break;

    case TargetKind::Function:
    case TargetKind::Import:
      // Conditional tail call to another function - check pre-resolved call target
      if (const auto* callTarget = findCallTarget(base)) {
        if (callTarget->isFunction()) {
          auto* targetFn = callTarget->asFunction();
          emitCtx.reference(targetFn->name());
          println("\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);
          println("\t\t{}(ctx, base);", targetFn->name());
          println("\t\treturn;");
          println("\t}}");
        } else if (callTarget->isImport()) {
          const auto& importTarget = std::get<CallTarget::ToImport>(callTarget->value);
          std::string func_name = "__imp__" + importTarget.name;
          std::replace(func_name.begin(), func_name.end(), '@', '_');
          std::replace(func_name.begin(), func_name.end(), '.', '_');
          emitCtx.reference(func_name);
          println("\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);
          println("\t\t{}(ctx, base);", func_name);
          println("\t\treturn;");
          println("\t}}");
        }
      } else if (const FunctionNode* direct = graph().getFunction(target)) {
        // No pre-resolved CallTarget for this site, but the graph already knows a function at
        // the target: emit the conditional tail call rather than aborting on the first taken
        // branch.
        if (graph().isImport(target)) {
          std::string func_name = "__imp__" + direct->name();
          std::replace(func_name.begin(), func_name.end(), '@', '_');
          std::replace(func_name.begin(), func_name.end(), '.', '_');
          emitCtx.reference(func_name);
          println("\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);
          println("\t\t{}(ctx, base);", func_name);
          println("\t\treturn;");
          println("\t}}");
        } else {
          emitCtx.reference(direct->name());
          println("\tif ({}{}.{}) {{", not_ ? "!" : "", cr(insn.operands[0]), cond);
          println("\t\t{}(ctx, base);", direct->name());
          println("\t\treturn;");
          println("\t}}");
        }
      } else if (goto_own_label()) {
        // rex-patch: target is a label of this function; the goto is already emitted
      } else {
        REXCODEGEN_ERROR("Unresolved conditional branch to 0x{:08X} from 0x{:08X} (no CallTarget)",
                         target, base);
        println("\tif ({}{}.{}) REX_FATAL(\"Unresolved branch from 0x{:08X} to 0x{:08X}\");",
                not_ ? "!" : "", cr(insn.operands[0]), cond, base, target);
      }
      break;

    case TargetKind::Unknown:
      if (goto_own_label()) {
        break;
      }
      if (const FunctionNode* direct = graph().getFunction(target)) {
        emit_call_to(direct);
        break;
      }
      REXCODEGEN_ERROR("Unresolved conditional branch to 0x{:08X} from 0x{:08X}", target, base);
      println("\t// ERROR: conditional branch to unknown address 0x{:08X}", target);
      println("\tif ({}{}.{}) REX_FATAL(\"Unresolved branch from 0x{:08X} to 0x{:08X}\");",
              not_ ? "!" : "", cr(insn.operands[0]), cond, base, target);
      break;
  }
}'''


def function_span(text: str) -> tuple[int, int]:
    start = text.find(FUNC_SIG)
    if start < 0:
        raise SystemExit("emit_conditional_branch not found; the SDK moved, re-check the patch")
    brace = text.index("{", start)
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return start, i + 1
    raise SystemExit("unbalanced braces in emit_conditional_branch; the SDK moved")


CALL_MARKER = "// rex-patch: call-target fallback"
CALL_OLD = """  // No pre-resolved target found - this is an error
"""
CALL_NEW = """  // rex-patch: call-target fallback. The analyzer does not always record a CallTarget for a branch
  // into a function it knows; when the graph has one at this address, call it instead of aborting.
  if (const FunctionNode* direct = graph().getFunction(address)) {
    if (graph().isImport(address)) {
      std::string func_name = "__imp__" + direct->name();
      std::replace(func_name.begin(), func_name.end(), '@', '_');
      std::replace(func_name.begin(), func_name.end(), '.', '_');
      emitCtx.reference(func_name);
      println("\t{}(ctx, base);", func_name);
    } else {
      emitCtx.reference(direct->name());
      println("\t{}(ctx, base);", direct->name());
    }
    return;
  }

  // No pre-resolved target found - this is an error
"""


def patch_call_fallback(path: pathlib.Path) -> str:
    text = path.read_text(encoding="utf-8")
    if CALL_MARKER in text:
        return "already applied"
    if CALL_OLD not in text:
        raise SystemExit(f"{path}: call-target anchor not found; the SDK moved")
    path.write_text(text.replace(CALL_OLD, CALL_NEW, 1), encoding="utf-8")
    return "patched"


LDBRX_MARKER = "bool build_ldbrx(BuilderContext& ctx)"

LDBRX_FUNC = r"""
// rex-patch: ldbrx. The decoder knows the mnemonic but the builder table never had it, so every
// site compiled to REX_UNIMPLEMENTED and the guest threw on the first one it reached (v68 died on
// exactly that, inside the kernel's own code). Same shape as lwbrx, one word wider.
bool build_ldbrx(BuilderContext& ctx) {
  ctx.print("\t{}.u64 = __builtin_bswap64({}(", ctx.r(ctx.insn.operands[0]),
            ctx.mmio_check_x_form() ? "REX_MM_LOAD_U64" : "REX_LOAD_U64");
  if (ctx.insn.operands[1] != 0)
    ctx.print("{}.u32 + ", ctx.r(ctx.insn.operands[1]));
  ctx.println("{}.u32));", ctx.r(ctx.insn.operands[2]));
  return true;
}
"""

LWBRX_BODY = r"""bool build_lwbrx(BuilderContext& ctx) {
  ctx.print("\t{}.u64 = __builtin_bswap32({}(", ctx.r(ctx.insn.operands[0]),
            ctx.mmio_check_x_form() ? "REX_MM_LOAD_U32" : "REX_LOAD_U32");
  if (ctx.insn.operands[1] != 0)
    ctx.print("{}.u32 + ", ctx.r(ctx.insn.operands[1]));
  ctx.println("{}.u32));", ctx.r(ctx.insn.operands[2]));
  return true;
}
"""


def patch_ldbrx(root: pathlib.Path) -> str:
    mem = root / "src/codegen/builders/memory.cpp"
    hdr = root / "src/codegen/builders.h"
    dispatch = root / "src/codegen/instruction_dispatch.cpp"

    text = mem.read_text(encoding="utf-8")
    if LDBRX_MARKER in text:
        return "already applied"
    if LWBRX_BODY not in text:
        raise SystemExit(f"{mem}: build_lwbrx anchor not found; the SDK moved")
    mem.write_text(text.replace(LWBRX_BODY, LWBRX_BODY + LDBRX_FUNC, 1), encoding="utf-8")

    text = hdr.read_text(encoding="utf-8")
    anchor = "bool build_lwbrx(BuilderContext& ctx);\n"
    if anchor not in text:
        raise SystemExit(f"{hdr}: declaration anchor not found; the SDK moved")
    hdr.write_text(text.replace(anchor, anchor + "bool build_ldbrx(BuilderContext& ctx);\n", 1),
                   encoding="utf-8")

    text = dispatch.read_text(encoding="utf-8")
    anchor = "      {PPC_INST_LWBRX, build_lwbrx},\n"
    if anchor not in text:
        raise SystemExit(f"{dispatch}: dispatch anchor not found; the SDK moved")
    dispatch.write_text(text.replace(anchor, anchor + "      {PPC_INST_LDBRX, build_ldbrx},\n", 1),
                        encoding="utf-8")
    return "patched"


def patch(path: pathlib.Path) -> str:
    text = path.read_text(encoding="utf-8")
    start, end = function_span(text)
    if MARKER in text[start:end]:
        return "already applied"
    path.write_text(text[:start] + NEW_FUNC + text[end:], encoding="utf-8")
    return "patched"


def main(argv: list[str]) -> int:
    root = pathlib.Path(argv[1] if len(argv) > 1 else "upstream/rexglue-sdk")
    target = root / "src/codegen/builders/context.cpp"
    if not target.is_file():
        raise SystemExit(f"{target}: not found")
    print(f"{target}: {patch(target)}")
    print(f"{target}: call fallback {patch_call_fallback(target)}")
    print(f"{target}: ldbrx {patch_ldbrx(root)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
