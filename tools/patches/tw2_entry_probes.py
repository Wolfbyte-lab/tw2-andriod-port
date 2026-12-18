#!/usr/bin/env python3
"""Insert an entry probe at the top of two generated guest function bodies.

tw2de (2026-12-18): the probes in src/tw2_missing_funcs.cpp that go through
FunctionDispatcher::SetFunction only see indirect calls. The generated code consults the dispatcher's table for an
indirect call and nothing else, so a direct bl never reaches a table wrapper. The 12:00 run is the proof: the
renderer init probe read zero calls while the init had plainly run, because the init is called by a direct bl at
0x828995F8.

These probes are therefore inserted into the generated body itself, as the first statement, so every caller is
counted however it arrives. Each probe logs and returns; the body then runs unchanged.

Idempotent: a body that already calls its probe is left alone. Fails loudly when a target function is not in the
generated sources, so a run cannot quietly measure nothing.

Usage: python3 tools/patches/tw2_entry_probes.py generated_src
"""

import glob
import pathlib
import re
import sys

# guest address -> probe symbol defined in src/tw2_missing_funcs.cpp
TARGETS = {
    "sub_828A33B8": "TW2_EntryProbe_StateHandler",
    "sub_828A4248": "TW2_EntryProbe_RendererInit",
}

# symbol -> probe inserted just before the body's closing brace. An entry count alone cannot tell an execution
# from an entry, and the run at 13:40 showed the bctrl running in a body that had not been entered.
EXIT_TARGETS = {
    "sub_828A33B8": "TW2_EntryProbe_StateHandlerExit",
}

FUNC_RE = re.compile(r'DEFINE_REX_FUNC\((sub_[0-9A-Fa-f]{8})\)')
DECL_RE = re.compile(r'extern "C" void (TW2_EntryProbe_[A-Za-z0-9_]+)\(PPCContext&, uint8_t\*\);')


def add_decl(text, name):
    if DECL_RE.search(text) and any(m.group(1) == name for m in DECL_RE.finditer(text)):
        return text
    anchor = re.search(r"^#include .*$", text, re.M)
    if not anchor:
        return None
    decl = 'extern "C" void %s(PPCContext& ctx, uint8_t* base);\n' % name
    return text[: anchor.end()] + "\n" + decl + text[anchor.end():]


def main():
    generated = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "generated_src")
    if not generated.is_dir():
        sys.stderr.write("no generated sources under %s\n" % generated)
        return 1

    done = {}
    done_exit = {}
    for path in sorted(glob.glob(str(generated / "*.cpp"))):
        text = pathlib.Path(path).read_text(encoding="utf-8", errors="replace")
        changed = text
        for match in list(FUNC_RE.finditer(text)):
            symbol = match.group(1)
            name = TARGETS.get(symbol)
            if name is None:
                continue
            if ("%s(ctx, base);" % name) in changed:
                done.setdefault(symbol, path)
                continue
            with_decl = add_decl(changed, name)
            if with_decl is None:
                sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                return 1
            changed = with_decl
            # Re-find after the declaration insertion, which shifts every offset, then insert after the body brace.
            again = FUNC_RE.search(changed, 0)
            while again is not None:
                if again.group(1) == symbol:
                    brace = changed.find("{", again.end())
                    if brace < 0:
                        sys.stderr.write("%s: %s has no body brace\n" % (path, symbol))
                        return 1
                    changed = changed[: brace + 1] + "\n\t%s(ctx, base);" % name + changed[brace + 1 :]
                    break
                again = FUNC_RE.search(changed, again.end())
            done.setdefault(symbol, path)
        for match in list(FUNC_RE.finditer(changed)):
            symbol = match.group(1)
            name = EXIT_TARGETS.get(symbol)
            if name is None:
                continue
            if ("%s(ctx, base);" % name) in changed:
                done_exit.setdefault(symbol, path)
                continue
            with_decl = add_decl(changed, name)
            if with_decl is None:
                sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                return 1
            changed = with_decl
            again = FUNC_RE.search(changed, 0)
            while again is not None:
                if again.group(1) == symbol:
                    brace = changed.find("{", again.end())
                    if brace < 0:
                        sys.stderr.write("%s: %s has no body brace\n" % (path, symbol))
                        return 1
                    depth = 0
                    close = -1
                    for i in range(brace, len(changed)):
                        if changed[i] == "{":
                            depth += 1
                        elif changed[i] == "}":
                            depth -= 1
                            if depth == 0:
                                close = i
                                break
                    if close < 0:
                        sys.stderr.write("%s: %s body has no closing brace\n" % (path, symbol))
                        return 1
                    changed = changed[:close] + "\n\t%s(ctx, base);\n" % name + changed[close:]
                    break
                again = FUNC_RE.search(changed, again.end())
            done_exit.setdefault(symbol, path)

        if changed != text:
            pathlib.Path(path).write_text(changed, encoding="utf-8")
            print("%s: inserted %s" % (path, ", ".join(sorted(n for s, n in TARGETS.items() if done.get(s) == path))))

    missing = [s for s in TARGETS if s not in done]
    if missing:
        sys.stderr.write("entry probe targets not found in the generated sources: %s\n" % ", ".join(missing))
        return 1
    missing_exit = [s for s in EXIT_TARGETS if s not in done_exit]
    if missing_exit:
        sys.stderr.write("exit probe targets not found: %s\n" % ", ".join(missing_exit))
        return 1
    for symbol, path in sorted(done.items()):
        print("entry probe %s -> %s (%s)" % (symbol, TARGETS[symbol], path))
    for symbol, path in sorted(done_exit.items()):
        print("exit probe %s -> %s (%s)" % (symbol, EXIT_TARGETS[symbol], path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
