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

import bisect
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

# work948: spacing-tolerant, as tw2_guest_probes DEF_RE already is; a
# spaced DEFINE was reported as a missing target.
FUNC_RE = re.compile(r'DEFINE_REX_FUNC\(\s*(sub_[0-9A-Fa-f]{8})\s*\)')
# work843: accept the parameter names add_decl itself writes; the old pattern
# required unnamed parameters, so it never recognised its own declarations and
# the BEFORE pass added a duplicate declaration on every run.
DECL_RE = re.compile(r'extern "C" void (TW2_EntryProbe_[A-Za-z0-9_]+)\(PPCContext&(?: ctx)?, uint8_t\*(?: base)?\);')


# work913: comment/string masking. The work849/874/908 checks asked only
# whether "//" or "/*" appeared before a site, so a call shape inside a
# string literal counted as code (and was rewritten), a "//" inside a
# string masked the real call after it, and a "/*" inside a // comment
# masked everything up to the next "*/". Tokenise comments and literals
# in one left-to-right pass instead; spans are cached per text object
# because the callers ask about many sites in the same file.
# work977: multi-char literals ('//', L'/*') are not comment
# starts, a spliced // comment continues past the newline, digit
# separators are not literals; comments around a directive do not
# hide it, and a literal-nonzero #elif proves a branch was taken.
_MASK_RE = re.compile(
    r'//(?:[^\n]*\\\r?\n)*[^\n]*|/\*.*?\*/|/\*.*'
    r'|R"([A-Za-z0-9_]{0,16})\((?:.|\n)*?\)\1"'
    r'|"(?:\\.|[^"\\\n])*"'
    r"|(?<![0-9A-Za-z_])(?:u8|u|U|L)?'(?:\\.|[^'\\\n])+'",
    re.S)
_mask_cache = [None, (), ()]

# work948: preprocessor-dead regions are not code either (work943 fixed
# this in tw2_import_overrides.py only). A probe/call/entry shape inside
# #if 0 was counted as placed/engaged here, suppressing the fail-loud
# assertions for an instrument with no live site. Only branches provably
# dead under every macro definition are masked: a literal-zero
# #if/#elif branch, and a #elif/#else branch after a provably-taken
# literal-nonzero branch. Anything else is treated as live, so a live
# site is never masked by this pass.
_DIRECTIVE_RE = re.compile(
    r"[ \t]*(?:/\*.*?\*/[ \t]*)*(?:\*/[ \t]*)?(#)[ \t]*"
    r"(?:/\*.*?\*/[ \t]*)*(if|ifdef|ifndef|elif|else|endif)\b(.*)")
_LITERAL_RE = re.compile(r"\(?[ \t]*(0[xX][0-9A-Fa-f]+|[0-9]+)[uUlL]*[ \t]*\)?"
                         r"[ \t]*(?://.*|/\*.*\*/)?[ \t]*\r?$")


def _literal_value(rest):
    """0 / nonzero for a bare integer-literal condition, else None.

    work948: int(digits, 0) raised ValueError on octal literals with a
    nonzero digit (#if 010 is a live branch in C), crashing the patch
    script; parse hex/octal/decimal explicitly. An invalid octal
    (#if 08) is not a literal here, so the branch stays live.
    """
    rest = re.sub(r"^(?:/\*.*?\*/[ \t]*)+", "", rest.strip())
    m = _LITERAL_RE.match(rest)
    if not m:
        return None
    digits = m.group(1)
    if digits[:2] in ("0x", "0X"):
        return int(digits, 16)
    if len(digits) > 1 and digits[0] == "0":
        return int(digits, 8) if all(c in "01234567" for c in digits) else None
    return int(digits, 10)


def _dead_spans(text, masked):
    """Spans of lines in provably-dead conditional branches."""
    def in_masked(pos):
        i = bisect.bisect_right(masked, (pos, float("inf"))) - 1
        return i >= 0 and masked[i][0] <= pos < masked[i][1]

    spans = []
    # Frame: [parent_dead, branch_dead, taken_known]
    stack = []
    dead_start = None
    pos = 0
    for line in text.splitlines(keepends=True):
        line_start, pos = pos, pos + len(line)
        enclosing_dead = (stack[-1][0] or stack[-1][1]) if stack else False
        line_dead = enclosing_dead
        m = _DIRECTIVE_RE.match(line)
        if m and not in_masked(line_start + m.start(1)):
            word, rest = m.group(2), m.group(3)
            if word in ("if", "ifdef", "ifndef"):
                value = _literal_value(rest) if word == "if" else None
                stack.append([enclosing_dead, value == 0, bool(value)])
            elif word == "elif" and stack:
                frame = stack[-1]
                value = _literal_value(rest)
                line_dead = frame[0]
                frame[1] = frame[2] or value == 0
                if value:
                    frame[2] = True
            elif word == "else" and stack:
                frame = stack[-1]
                line_dead = frame[0]
                frame[1] = frame[2]
            elif word == "endif" and stack:
                line_dead = stack[-1][0]
                stack.pop()
        if line_dead and dead_start is None:
            dead_start = line_start
        elif not line_dead and dead_start is not None:
            spans.append((dead_start, line_start))
            dead_start = None
    if dead_start is not None:
        spans.append((dead_start, len(text)))
    return spans


def _masked_spans(text):
    if _mask_cache[0] is text:
        return _mask_cache[1]
    masked = tuple(m.span() for m in _MASK_RE.finditer(text))
    dead = _dead_spans(text, masked)
    _mask_cache[2] = tuple(dead)
    if dead:
        merged = []
        for start, end in sorted(masked + tuple(dead)):
            if merged and start <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], end))
            else:
                merged.append((start, end))
        masked = tuple(merged)
    _mask_cache[0], _mask_cache[1] = text, masked
    return masked


def _is_code(text, pos):
    """True if pos is in code, not in a comment or a string/char literal."""
    spans = _masked_spans(text)
    i = bisect.bisect_right(spans, (pos, float("inf"))) - 1
    return i < 0 or not (spans[i][0] <= pos < spans[i][1])

def _span_at(text, pos):
    spans = _masked_spans(text)
    i = bisect.bisect_right(spans, (pos, float("inf"))) - 1
    return spans[i] if i >= 0 and spans[i][0] <= pos < spans[i][1] else None


def _is_dead(text, pos):
    _masked_spans(text)
    spans = _mask_cache[2]
    i = bisect.bisect_right(spans, (pos, float("inf"))) - 1
    return i >= 0 and spans[i][0] <= pos < spans[i][1]


def _line_offsets(lines, base):
    offsets, pos = [], base
    for line in lines:
        offsets.append(pos)
        pos += len(line) + 1
    return offsets


def _line_is_code(text, line, offset):
    """work948: the line's first token is live code, not the interior of
    a block comment / raw string / #if 0 region (whose masked span
    starts before the line). A line starting with a string literal or
    a block comment is code; its span starts at the line itself."""
    stripped = line.lstrip()
    if not stripped:
        return False
    pos = offset + (len(line) - len(stripped))
    if _is_dead(text, pos):
        return False
    span = _span_at(text, pos)
    return span is None or span[0] == pos


def probe_placed(text, name):
    """True if a code occurrence in text calls the probe (work849: a probe
    call quoted in a // comment counted as placed and the real probe was
    never inserted; work874: same for /* */ comments, and a call written
    without the exact "(ctx, base)" spacing was not recognised, so a second
    probe was inserted beside it)."""
    # work948: \b -- xTW2_EntryProbe_AC688(ctx, base); is a different
    # function and must not count as this probe placed.
    for m in re.finditer(r"\b" + re.escape(name) + r"\s*\(\s*ctx\s*,\s*base\s*\);", text):
        if _is_code(text, m.start()):
            return True
    return False


def squash(text):
    return re.sub(r"\s+", "", text).lower()


def add_decl(text, name):
    # work874: a declaration quoted in a comment does not declare anything.
    if any(m.group(1) == name and _is_code(text, m.start())
           for m in DECL_RE.finditer(text)):
        return text
    # work948: the first #include may sit in a block comment or #if 0
    # (tw2_import_overrides anchors were fixed in work943); a declaration
    # inserted there declares nothing.
    anchor = next((m for m in re.finditer(r"^#include .*$", text, re.M)
                   if _is_code(text, m.start())), None)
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
        # work913: a DEFINE_REX_FUNC quoted in a comment/string is not the
        # definition, and the body ends at its matching brace -- the old
        # "last } before the next DEFINE" let a plain helper sitting after
        # the body steal the BEFORE exit probe (its restgprlr was last).
        if match.group(1) == symbol and _is_code(text, match.start()):
            brace = _first_code_brace(text, match.end())
            if brace < 0:
                return None
            close = _matching_brace(text, brace)
            if close is None:
                # Unbalanced braces (preprocessor-split body): fall back to
                # the next-DEFINE boundary rather than fail the build.
                nxt = FUNC_RE.search(text, match.end())
                end = nxt.start() if nxt is not None else len(text)
                close = text.rfind("}", brace, end)
                if close < 0:
                    return None
            return (match.start(), brace, close)
        match = FUNC_RE.search(text, match.end())
    return None


def _first_code_brace(text, start):
    i = text.find("{", start)
    while i >= 0 and not _is_code(text, i):
        i = text.find("{", i + 1)
    return i


def _matching_brace(text, brace):
    spans = _masked_spans(text)
    depth, i, si = 0, brace, bisect.bisect_right(spans, (brace, float("inf")))
    while i < len(text):
        if si < len(spans) and spans[si][0] <= i:
            i = spans[si][1]
            si += 1
            continue
        c = text[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return None


def main():
    if len(sys.argv) > 2:
        sys.stderr.write("usage: tw2_entry_probes.py [generated_src]\n")
        return 2
    generated = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "generated_src")
    if not generated.is_dir():
        sys.stderr.write("no generated sources under %s\n" % generated)
        return 1

    entry_done = {}
    after_done = []
    before_done = []
    for path in sorted(glob.glob(str(generated / "*.cpp"))):
        text = pathlib.Path(path).read_text(encoding="utf-8", errors="surrogateescape")
        changed = text

        for symbol, name in ENTRY_TARGETS.items():
            rng = body_range(changed, symbol)
            if rng is None:
                continue
            # 597: scoped to this body -- a probe call elsewhere in the file
            # (declaration, another function) must not count as inserted.
            if probe_placed(changed[rng[0] : rng[2]], name):
                # work849: repair a missing declaration in a partially
                # patched (e.g. cache-restored) file instead of leaving an
                # undeclared call for the compiler to reject.
                with_decl = add_decl(changed, name)
                if with_decl is None:
                    sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                    return 1
                changed = with_decl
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
                if probe_placed(changed[rng[0] : rng[2]], name):
                    with_decl = add_decl(changed, name)
                    if with_decl is None:
                        sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                        return 1
                    changed = with_decl
                    after_done.append((symbol, name, path))
                    continue
                with_decl = add_decl(changed, name)
                if with_decl is None:
                    sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                    return 1
                changed = with_decl
                rng = body_range(changed, symbol)
                lines = changed[rng[1] : rng[2]].split("\n")
                offsets = _line_offsets(lines, rng[1])
                want = squash(comment)
                placed = False

                def insert_after(j):
                    # work849: only after a complete statement. After a
                    # brace-less if/for/while header the probe would become
                    # that header's body (the real statement then runs
                    # unconditionally); mid-multi-line-statement it would
                    # not compile. Fail loud instead of either.
                    if not re.search(r";\s*(//.*)?$", lines[j]):
                        sys.stderr.write("%s: %s: statement after %s is not complete on one line: %s\n"
                                         % (path, symbol, comment, lines[j].strip()))
                        raise SystemExit(1)
                    lines[j] = lines[j] + "\n\t%s(ctx, base);" % name
                    return True

                for i, line in enumerate(lines):
                    if squash(line) != want:
                        continue
                    # work948: an anchor quoted inside a /* */ block (or
                    # #if 0) is not the generated instruction comment;
                    # the probe used to land after a dead statement
                    # inside the block and never run. A real anchor is
                    # a line comment whose own masked span starts at
                    # the // itself, in live code.
                    pos = offsets[i] + (len(line) - len(line.lstrip()))
                    span = _span_at(changed, pos)
                    if _is_dead(changed, pos) or span is None or span[0] != pos:
                        continue
                    for j in range(i + 1, len(lines)):
                        probe = lines[j].strip()
                        if not probe or probe.startswith("//"):
                            continue
                        if not _line_is_code(changed, lines[j], offsets[j]):
                            continue
                        placed = insert_after(j)
                        break
                    if placed:
                        break
                # work849: the 0x37c/+892 fallbacks below are specific to
                # the lwz anchor; applying them to the bctrl/bl anchors
                # silently placed those probes after an unrelated load
                # instead of failing loudly when the comment format moved.
                if not placed and "0x37c" in comment:
                    for j, line in enumerate(lines):
                        squashed = squash(line)
                        if _line_is_code(changed, line, offsets[j]) and "rex_load" in squashed and "0x37c" in squashed and "ctx.r31" in squashed:
                            if insert_after(j):
                                placed = True
                                break
                if not placed and "0x37c" in comment:
                    for j, line in enumerate(lines):
                        squashed = squash(line)
                        if _line_is_code(changed, line, offsets[j]) and "0x37c" in squashed and "load" in squashed:
                            if insert_after(j):
                                placed = True
                                break
                if not placed and "0x37c" in comment:
                    # the codegen may print the displacement in decimal
                    for j, line in enumerate(lines):
                        squashed = squash(line)
                        if _line_is_code(changed, line, offsets[j]) and "+892" in squashed and "load" in squashed:
                            if insert_after(j):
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
            if body_range(changed, symbol) is None:
                continue
            for statement, name in items:
                with_decl = add_decl(changed, name)
                if with_decl is None:
                    sys.stderr.write("%s: no #include to anchor the declaration of %s\n" % (path, name))
                    return 1
                changed = with_decl
                # work849: recompute per item -- a previous item's insertion
                # shifts the closing brace, and a stale rng truncates the
                # searched tail (latent while each symbol has one item).
                rng = body_range(changed, symbol)
                lines = changed[rng[1] : rng[2]].split("\n")
                offsets = _line_offsets(lines, rng[1])
                placed = 0
                if not probe_placed(changed[rng[0] : rng[2]], name):
                    # work849: a restgprlr quoted in a // comment after the
                    # real epilogue used to win "last hit", putting the exit
                    # probe after the restore it is meant to precede.
                    # work874: a trailing comment after the epilogue
                    # statement used to make the hit invisible (fail loud).
                    # work948: same for a /* */ block, a string literal,
                    # or #if 0 after the epilogue -- the split("//")
                    # check saw none of those, so the exit probe landed
                    # inside the block and never ran. The statement
                    # occurrence itself must be in code; a trailing
                    # block comment is allowed like a trailing // one.
                    def _hit(i, line):
                        if not re.search(r"\);\s*(//.*|/\*.*\*/)?$", line.strip()):
                            return False
                        start = 0
                        while True:
                            k = line.find(statement, start)
                            if k < 0:
                                return False
                            if _is_code(changed, offsets[i] + k):
                                return True
                            start = k + 1
                    hits = [i for i, line in enumerate(lines) if _hit(i, line)]
                    if hits:
                        i = hits[-1]
                        prev = next((lines[k].strip() for k in range(i - 1, -1, -1)
                                     if lines[k].strip() and not lines[k].strip().startswith("//")
                                     and _line_is_code(changed, lines[k], offsets[k])), "")
                        if re.match(r"(if|else|for|while)\b", prev) and not prev.endswith((";", "{")):
                            sys.stderr.write("%s: %s: %s sits under a brace-less header (%s); "
                                             "the exit probe would steal its body\n"
                                             % (path, symbol, statement, prev))
                            return 1
                        # work843: lines[i], not the stale `line` left over from the
                        # AFTER search above -- that deleted the restgprlr epilogue
                        # statement and duplicated the after-anchor comment instead.
                        lines[i] = "\t%s(ctx, base);\n" % name + lines[i]
                        placed = 1
                else:
                    placed = -1
                if placed == 0:
                    sys.stderr.write("%s: %s: no statement %s to insert before\n" % (path, symbol, statement))
                    return 1
                changed = changed[: rng[1]] + "\n".join(lines) + changed[rng[2] :]
                before_done.append((symbol, name, path, placed))

        if changed != text:
            pathlib.Path(path).write_text(changed, encoding="utf-8", errors="surrogateescape")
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

    wanted_before = [(s, n) for s, items in BEFORE_STATEMENTS.items() for _, n in items]
    have_before = {(s, n) for s, n, _, _ in before_done}
    missing_before = [("%s/%s" % (s, n)) for s, n in wanted_before if (s, n) not in have_before]
    if missing_before:
        sys.stderr.write("before-statement probes not placed: %s\n" % ", ".join(missing_before))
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
