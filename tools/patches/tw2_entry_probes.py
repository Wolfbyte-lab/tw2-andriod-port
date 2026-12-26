#!/usr/bin/env python3
"""Insert probes into generated guest function bodies.

tw2de (2026-12-18): the probes in src/tw2_missing_funcs.cpp that go through FunctionDispatcher::SetFunction only see
indirect calls, because the generated code consults the dispatcher's table for an indirect call and nothing else. A
direct bl never reaches a table wrapper: the 12:00 run's renderer init probe read zero calls while the init had
plainly run.

So the probes go inside the generated body instead, at three places:

  ENTRY_TARGETS  - as the first statement of the function, so every caller is counted however it arrives.
  AFTER_STATEMENTS - directly after the statement a named guest instruction compiles to, so a value can be read at
                   exactly that point in the function.

Nothing is placed before a body's closing brace: the generated code ends each blr with `return;`, so a call there is
dead code, which is what the 14:40 run measured as "exits 0".

Idempotent: a body that already calls its probe is left alone. Fails loudly when a target is not found, so a run
cannot quietly measure nothing.

Usage: python3 tools/patches/tw2_entry_probes.py generated_src
"""

import glob
import pathlib
import re
import sys

# guest function symbol -> probe symbol defined in src/tw2_missing_funcs.cpp
ENTRY_TARGETS = {
    "sub_828A33B8": "TW2_EntryProbe_StateHandler",
    "sub_828A4248": "TW2_EntryProbe_RendererInit",
    "sub_828AC688": "TW2_EntryProbe_AC688",
    "sub_828AC4E8": "TW2_EntryProbe_AC4E8",
    # 595 (audit D): the freeze spin's entry args. 82D102E0 opens with
    # mflr; bl 8286BE40, so its entry r3/r4/r5 are 8286BE40's args (that
    # address has no recompiled function of its own to probe). 8286BDD8 is
    # the memcpy cluster's entry, probed for copy dst/src/length.
    "sub_82D102E0": "TW2_EntryProbe_D102E0",
    "sub_8286BDD8": "TW2_EntryProbe_CopyCluster",
    # 595: job worker/producer body probes. CI measured no direct call sites
    # to either hook in the generated sources, so call-site repointing alone
    # cannot prove engagement; a probe inside the body fires however the
    # guest arrives.
    "sub_82F78458": "TW2_EntryProbe_JobWorker",
    "sub_82881D50": "TW2_EntryProbe_JobCopy",
    # 597: guest InsertCallback body. 596 renut InsertCallback never printed;
    # this separates guest-never-calls from guest-calls-but-renut-never-sees.
    "sub_82D14EC8": "TW2_EntryProbe_InsertCallback",
}

# guest function symbol -> [(generated instruction comment, probe symbol)]
AFTER_STATEMENTS = {
    "sub_828A33B8": [
        ("// lwz r3,0x37c(r31)", "TW2_EntryProbe_AfterLoad"),
    ],
    "sub_828AC4E8": [
        ("// bctrl", "TW2_EntryProbe_AtBctrl"),
    ],
    "sub_828AC688": [
        ("// bl 0x828AC4E8", "TW2_EntryProbe_AfterAC4E8"),
    ],
}

# guest function symbol -> [(statement fragment, probe symbol)] inserted BEFORE the LAST line that contains the
# fragment. The epilogue is the last such line, and the last one is what the exit probe has to read: an earlier
# restore in the same body belongs to a different frame.
BEFORE_STATEMENTS = {
    "sub_828AC4E8": [
        ("restgprlr", "TW2_EntryProbe_AC4E8Exit"),
    ],
    "sub_828AC688": [
        ("restgprlr", "TW2_EntryProbe_AC688Exit"),
    ],
}

FUNC_RE = re.compile(r'DEFINE_REX_FUNC\((sub_[0-9A-Fa-f]{8})\)')
DECL_RE = re.compile(r'extern "C" void (TW2_EntryProbe_[A-Za-z0-9_]+)\(PPCContext&, uint8_t\*\);')


def squash(text):
    return re.sub(r"\s+", "", text).lower()


def add_decl(text, name):
    if any(m.group(1) == name for m in DECL_RE.finditer(text)):
        return text
    anchor = re.search(r"^#include .*$", text, re.M)
    if not anchor:
        return None
    decl = 'extern "C" void %s(PPCContext& ctx, uint8_t* base);\n' % name
    return text[: anchor.end()] + "\n" + decl + text[anchor.end():]


def body_range(text, symbol):
    """The function's text extent, bounded by the next DEFINE_REX_FUNC rather than by brace counting.

    The generated bodies carry braces inside comments and literals, so counting them found the wrong extent and the
    load probe then looked for 0x37c outside the function it was meant to be in. Functions in these files sit one
    after another at the top level, so the next DEFINE_REX_FUNC is a boundary that cannot be fooled.
    """
    match = FUNC_RE.search(text)
    while match is not None:
        if match.group(1) == symbol:
            brace = text.find("{", match.end())
            if brace < 0:
                return None
            nxt = FUNC_RE.search(text, match.end())
            end = nxt.start() if nxt is not None else len(text)
            close = text.rfind("}", brace, end)
            if close < 0:
                return None
            return (match.start(), brace, close)
        match = FUNC_RE.search(text, match.end())
    return None


def main():
    generated = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "generated_src")
    if not generated.is_dir():
        sys.stderr.write("no generated sources under %s\n" % generated)
        return 1

    entry_done = {}
    after_done = []
    before_done = []
    for path in sorted(glob.glob(str(generated / "*.cpp"))):
        text = pathlib.Path(path).read_text(encoding="utf-8", errors="replace")
        changed = text

        for symbol, name in ENTRY_TARGETS.items():
            rng = body_range(changed, symbol)
            if rng is None:
                continue
            # 597: scoped to this body -- a probe call elsewhere in the file
            # (declaration, another function) must not count as inserted.
            if ("%s(ctx, base);" % name) in changed[rng[0] : rng[2]]:
                entry_done.setdefault(symbol, path)
                continue
            with_decl = add_decl(changed, name)
            if with_decl is None:
                sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                return 1
            changed = with_decl
            rng = body_range(changed, symbol)
            changed = changed[: rng[1] + 1] + "\n\t%s(ctx, base);" % name + changed[rng[1] + 1 :]
            entry_done.setdefault(symbol, path)

        for symbol, items in AFTER_STATEMENTS.items():
            for comment, name in items:
                rng = body_range(changed, symbol)
                if rng is None:
                    continue
                if ("%s(ctx, base);" % name) in changed:
                    after_done.append((symbol, name, path))
                    continue
                with_decl = add_decl(changed, name)
                if with_decl is None:
                    sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                    return 1
                changed = with_decl
                rng = body_range(changed, symbol)
                lines = changed[rng[1] : rng[2]].split("\n")
                want = squash(comment)
                placed = False

                def insert_after(j):
                    lines[j] = lines[j] + "\n\t%s(ctx, base);" % name

                for i, line in enumerate(lines):
                    if squash(line) != want:
                        continue
                    for j in range(i + 1, len(lines)):
                        probe = lines[j].strip()
                        if not probe or probe.startswith("//"):
                            continue
                        insert_after(j)
                        placed = True
                        break
                    break
                if not placed:
                    for j, line in enumerate(lines):
                        squashed = squash(line)
                        if "rex_load" in squashed and "0x37c" in squashed and "ctx.r31" in squashed:
                            insert_after(j)
                            placed = True
                            break
                if not placed:
                    for j, line in enumerate(lines):
                        squashed = squash(line)
                        if "0x37c" in squashed and "load" in squashed:
                            insert_after(j)
                            placed = True
                            break
                if not placed:
                    # the codegen may print the displacement in decimal
                    for j, line in enumerate(lines):
                        squashed = squash(line)
                        if "+892" in squashed and "load" in squashed:
                            insert_after(j)
                            placed = True
                            break
                if not placed:
                    near = [l.strip() for l in lines if "load" in l.lower()][:8]
                    sys.stderr.write("%s: %s: no statement for %s; %d body lines; loads: %s\n"
                                     % (path, symbol, comment, len(lines), " | ".join(near)))
                    return 1
                changed = changed[: rng[1]] + "\n".join(lines) + changed[rng[2] :]
                after_done.append((symbol, name, path))

        for symbol, items in BEFORE_STATEMENTS.items():
            rng = body_range(changed, symbol)
            if rng is None:
                continue
            for statement, name in items:
                with_decl = add_decl(changed, name)
                if with_decl is None:
                    sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                    return 1
                if with_decl != changed:
                    changed = with_decl
                    rng = body_range(changed, symbol)
                lines = changed[rng[1] : rng[2]].split("\n")
                placed = 0
                if ("%s(ctx, base);" % name) not in changed:
                    hits = [i for i, line in enumerate(lines)
                            if statement in line and line.strip().endswith(");")]
                    if hits:
                        i = hits[-1]
                        lines[i] = "\t%s(ctx, base);\n" % name + line
                        placed = 1
                else:
                    placed = -1
                if placed == 0:
                    sys.stderr.write("%s: %s: no statement %s to insert before\n" % (path, symbol, statement))
                    return 1
                changed = changed[: rng[1]] + "\n".join(lines) + changed[rng[2] :]
                before_done.append((symbol, name, path, placed))

        if changed != text:
            pathlib.Path(path).write_text(changed, encoding="utf-8")
            print("%s: patched" % path)

    missing = [s for s in ENTRY_TARGETS if s not in entry_done]
    if missing:
        sys.stderr.write("entry probe targets not found: %s\n" % ", ".join(missing))
        return 1
    wanted_after = [(s, n) for s, items in AFTER_STATEMENTS.items() for _, n in items]
    have_after = {(s, n) for s, n, _ in after_done}
    missing_after = [("%s/%s" % (s, n)) for s, n in wanted_after if (s, n) not in have_after]
    if missing_after:
        sys.stderr.write("after-statement probes not placed: %s\n" % ", ".join(missing_after))
        return 1

    for symbol, path in sorted(entry_done.items()):
        print("entry probe %s -> %s (%s)" % (symbol, ENTRY_TARGETS[symbol], path))
    for symbol, name, path in after_done:
        print("after-statement probe %s -> %s (%s)" % (symbol, name, path))
    for symbol, name, path, n in before_done:
        print("before-statement probe %s -> %s x%d (%s)" % (symbol, name, n, path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
