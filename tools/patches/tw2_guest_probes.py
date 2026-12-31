#!/usr/bin/env python3
"""Repoint the generated call sites of the functions the renut GPU hooks cannot reach.

A renut hook is a definition of a guest function symbol, so the guest only reaches it through a call to that
symbol. 331 of the 343 hook addresses are not function entries in this image: they sit a small offset inside a
larger function, and the code at the hooked address is not what the hook was written for. renut's
Direct3D_CreateDevice address, 0x82D07C58, is a label inside a max-value loop in sub_82D07C18.

This script repoints every generated call to the enclosing function named in
tools/patches/tw2_guest_probe_targets.txt at tw2probe_<name>, defined in
renut_engine/gpu/tw2de_guest_probes.cpp. Each probe logs its first entries and then calls the real function, so
behaviour is unchanged; the device-creation probe additionally runs renut's own Direct3D_CreateDevice_hook at the
real entry point when the call looks like device creation.

Idempotent: a file that already calls tw2probe_ is left alone.

Usage: python3 tools/patches/tw2_guest_probes.py generated_src
"""

import bisect
import pathlib
import re
import sys

TARGETS_FILE = pathlib.Path(__file__).with_name("tw2_guest_probe_targets.txt")
DEF_RE = re.compile(r"DEFINE_REX_FUNC\(\s*(sub_[0-9A-Fa-f]+)\s*\)")
CALL_RE = re.compile(r"\b(sub_[0-9A-Fa-f]{6,8})\s*\(\s*ctx")
# 595 (audit A): the job-system hooks (renut_engine/cpu/tw2de_job_check.cpp,
# tw2de_native_crt.cpp) define sub_82F78458 / sub_82881D50 / sub_82881830 /
# sub_8234FE48, but generated direct calls go to __imp__sub_* (the recompiled
# body), which CALL_RE above cannot match (no word boundary before sub_ in
# __imp__sub_). Four device runs therefore had zero [jobs] lines and an empty
# worker registry: the hooks never engaged. For these four only, __imp__ call
# sites are repointed at tw2probe_sub_* (src/tw2_guest_probes.cpp), which calls
# the hook symbol; the hook then calls __imp__ itself, so the body runs once.
# Scoped to the job hooks on purpose: repointing every target's __imp__ calls
# would suddenly engage all D3D probes on direct calls and risk the fast menus.
JOB_HOOK_TARGETS = {"sub_82f78458", "sub_82881d50", "sub_82881830", "sub_8234fe48"}
IMP_CALL_RE = re.compile(r"\b__imp__(sub_[0-9A-Fa-f]{6,8})\s*\(\s*ctx")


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
_mask_cache = [None, ()]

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

def is_comment_line(text, pos):
    """True if pos sits in a comment (work849: a call shape in a pure //
    comment line was repointed and counted as job-hook engagement;
    work874: a trailing-comment call shape did the same, as did a table
    entry quoted in a comment). work913: string/char literals too."""
    return not _is_code(text, pos)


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


def load_targets():
    names = set()
    for line in TARGETS_FILE.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        names.add(line.split()[0].rstrip(",;").lower())  # work874: trailing punctuation never matched
    return names



# tw2de (2026-12-17): the declarations a generated file needs for the probes it now names, added only for the names it
# does not already declare. The generated tree is restored from a cache that already carries the marker comment from
# earlier runs, and the old code skipped the whole block when the marker was there, so a probe added later was
# referenced by the address table and never declared (tw2_android_init.cpp: "use of undeclared identifier
# tw2probe_sub_828ABB90"). This adds the missing ones whatever the marker says.
# work843: accept the parameter names add_decls itself writes (see entry probes).
DECL_RE = re.compile(r'extern "C" void (tw2probe_[A-Za-z0-9_]+)\(PPCContext&(?: ctx)?, uint8_t\*(?: base)?\);')


def add_decls(text, names, marker, comment):
    # work874: a declaration quoted in a comment does not declare anything.
    have = {m.group(1) for m in DECL_RE.finditer(text)
            if not is_comment_line(text, m.start())}
    missing = [n for n in sorted(set(names)) if n not in have]
    if not missing:
        return text
    # work948: first code #include only -- one in a block comment or
    # #if 0 anchors declarations where they declare nothing.
    anchor = next((m for m in re.finditer(r"^#include .*$", text, re.M)
                   if _is_code(text, m.start())), None)
    if not anchor:
        return None
    head = ("\n" if marker in text
            else f"\n// tw2de (2026-12-10): {comment}, tools/patches/tw2_guest_probes.py\n")
    block = head + "".join(f'extern "C" void {n}(PPCContext& ctx, uint8_t* base);\n' for n in missing)
    return text[: anchor.end()] + block + text[anchor.end():]


# work874: spacing/trailing-comma tolerant, matching tw2_import_overrides.py;
# the strict registrar shape silently left spaced entries unrepointed.
# work948: 0X addresses, a space before SetFunction's paren, and a
# registrar trailing comma (the table shape already tolerated the comma;
# tw2_import_overrides fixed its registrar in work913) silently left
# entries unrepointed.
TABLE_ENTRY = re.compile(r"\{\s*0[xX]([0-9A-Fa-f]+),\s*([A-Za-z0-9_]+)\s*,?\s*\}")
REGISTRAR_ENTRY = re.compile(r"SetFunction\s*\(\s*0[xX]([0-9A-Fa-f]+),\s*([A-Za-z0-9_]+)\s*,?\s*\)")


def repoint_definitions(root, targets):
    """Point the address table and the registrar at the probe, so indirect entry is covered too.

    The call-site pass only reaches calls the recompiler emitted as a direct call to the symbol. A guest function
    entered through a function pointer, a vtable or the module's own dispatch table is never seen that way, so for
    those the probe would stay silent. Both the address->function table and the registrar are generated, so pointing
    their entry at the probe covers indirect entry; the probe still calls the original symbol, so the guest body runs
    exactly once either way.
    """
    changed = 0
    engaged = set()
    for filename, pattern in (("tw2_android_init.cpp", TABLE_ENTRY),
                              ("tw2_android_register.cpp", REGISTRAR_ENTRY)):
        path = root / filename
        if not path.is_file():
            # work913: silently skipping meant indirect entry stayed
            # unprobed with nothing in the log (import overrides already
            # warns/fails for the same missing files).
            print(f"warning: {path} is missing; definition entries there "
                  "were not repointed", file=sys.stderr)
            continue
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        out = []
        last = 0
        hits = 0
        # work849: per file -- this set used to accumulate across both
        # files, adding the first file's declarations to the second.
        used = set()
        already = set()
        for m in pattern.finditer(text):
            if is_comment_line(text, m.start()):
                continue
            name = m.group(2)
            if name.startswith("tw2probe_") and (name[9:].lower() in targets
                                                 or name[9:].lower() in JOB_HOOK_TARGETS):
                already.add(name)
                continue
            # 595: a job hook's table entry may point at __imp__sub_* (the body),
            # bypassing the hook on indirect entry too; repoint those as well.
            # work874: the same bypass applied to any regular target whose
            # entry points at __imp__sub_*, and a job hook absent from the
            # targets file was never repointed here at all (the assertion
            # then failed loud, but only for the two required hooks).
            if name.startswith("__imp__") and (name[7:].lower() in targets
                                               or name[7:].lower() in JOB_HOOK_TARGETS):
                name = name[7:]
            if name.lower() not in targets and name.lower() not in JOB_HOOK_TARGETS:
                continue
            start, end = m.span(2)
            out.append(text[last:start])
            out.append("tw2probe_" + name)
            last = end
            used.add(name)
            hits += 1
        if out:
            out.append(text[last:])
            new_text = "".join(out)
        else:
            new_text = text
        if not used and not already:
            continue
        # work849: already-repointed entries also get their declarations
        # repaired, not only entries repointed by this run.
        declared = add_decls(new_text, ["tw2probe_" + n for n in used] + sorted(already),
                             "definition probes", "definition probes")
        if declared is None:
            print(f"error: {path} has no #include line to anchor the probe declarations", file=sys.stderr)
            return -1, set()
        if declared != text:
            path.write_text(declared, encoding="utf-8", errors="surrogateescape")
        changed += hits
        engaged |= {n.lower() for n in used}
        engaged |= {n[9:].lower() for n in already}
    return changed, engaged


def main(argv):
    if len(argv) > 2:
        print("usage: tw2_guest_probes.py [generated_src]", file=sys.stderr)
        return 2
    root = pathlib.Path(argv[1] if len(argv) > 1 else "generated_src")
    if not root.is_dir():
        print(f"error: {root} is not a directory", file=sys.stderr)
        return 1
    targets = load_targets()
    if not targets:
        print(f"error: no targets in {TARGETS_FILE}", file=sys.stderr)
        return 1

    files_changed = 0
    calls_repointed = 0
    job_calls = {}
    for path in sorted(root.glob("*.cpp")):
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        # tw2de (2026-12-17): a file that already carries probes is not skipped any more. CALL_RE cannot match a call
        # that was repointed already ("tw2probe_sub_X(ctx": the character before sub_ is a word character, so the
        # leading \b fails), so re-running is still idempotent, and a probe added later now reaches the call sites in
        # files an earlier run had touched.
        # work913: a DEFINE quoted in a comment/string is not a body, and
        # the enclosing body is the one whose braces contain the call --
        # "last DEFINE before the call" attributed a plain helper after
        # sub_X to sub_X itself, so the helper's call to sub_X was
        # recursion-exempted and never repointed.
        defs = []
        for m in DEF_RE.finditer(text):
            if is_comment_line(text, m.start()):
                continue
            brace = text.find("{", m.end())
            while brace >= 0 and is_comment_line(text, brace):
                brace = text.find("{", brace + 1)
            end = _matching_brace(text, brace) if brace >= 0 else None
            defs.append((m.start(), m.group(1), end if end is not None else len(text)))
        # work948: a file with no DEFINE_REX_FUNC (a plain helper file)
        # was skipped whole -- its call sites were never repointed and
        # its probe declarations never repaired. enclosing_name returns
        # None for every call there, which is the correct attribution.
        starts = [d[0] for d in defs]

        def enclosing_name(pos):
            i = bisect.bisect_right(starts, pos) - 1
            while i >= 0:
                if defs[i][0] <= pos < defs[i][2]:
                    return defs[i][1]
                i -= 1
            return None
        edits = []
        used = []
        # 595: __imp__ direct calls to the job hooks (see JOB_HOOK_TARGETS).
        for m in IMP_CALL_RE.finditer(text):
            if is_comment_line(text, m.start()):
                continue
            name = m.group(1)
            if name.lower() not in JOB_HOOK_TARGETS:
                continue
            enclosing = enclosing_name(m.start())
            if enclosing is not None and enclosing.lower() == name.lower():
                continue
            edits.append((m.start(), "__imp__" + name, name))
            used.append(name)
        for m in CALL_RE.finditer(text):
            if is_comment_line(text, m.start()):
                continue
            name = m.group(1)
            if name.lower() not in targets:
                continue
            enclosing = enclosing_name(m.start())
            # A recursive call inside the function's own body stays a plain call: the probe would otherwise
            # re-enter itself on every level.
            if enclosing is not None and enclosing.lower() == name.lower():
                continue
            edits.append((m.start(), name, name))
            used.append(name)
        if not edits:
            # work849: an already-repointed file whose declarations were
            # lost (partial/cache-restored state) was left undeclared.
            referenced = sorted(set(re.findall(r"\btw2probe_(sub_[0-9A-Fa-f]+)\b", text)))
            if referenced:
                declared = add_decls(text, ["tw2probe_" + n for n in referenced],
                                     "call-site probes", "call-site probes")
                if declared is None:
                    print(f"error: {path} has no #include line to anchor the declarations", file=sys.stderr)
                    return 1
                if declared != text:
                    path.write_text(declared, encoding="utf-8", errors="surrogateescape")
                    print(f"{path.name}: declarations repaired")
            continue
        edits.sort()
        pieces = []
        last = 0
        for pos, old_name, name in edits:
            pieces.append(text[last:pos])
            pieces.append("tw2probe_" + name)
            last = pos + len(old_name)
        pieces.append(text[last:])
        new_text = "".join(pieces)

        referenced = sorted(set(re.findall(r"\btw2probe_(sub_[0-9A-Fa-f]+)\b", new_text)))
        declared = add_decls(new_text, ["tw2probe_" + n for n in used + referenced],
                             "call-site probes", "call-site probes")
        if declared is None:
            print(f"error: {path} has no #include line to anchor the declarations", file=sys.stderr)
            return 1
        new_text = declared

        path.write_text(new_text, encoding="utf-8", errors="surrogateescape")
        files_changed += 1
        calls_repointed += len(edits)
        for name in used:
            if name.lower() in JOB_HOOK_TARGETS:
                job_calls[name.lower()] = job_calls.get(name.lower(), 0) + 1
        print(f"{path.name}: {len(edits)} call site(s) to {len(set(used))} function(s)")

    print(f"{calls_repointed} call site(s) repointed in {files_changed} file(s)")

    definitions, engaged = repoint_definitions(root, targets)
    if definitions < 0:
        return 1
    print(f"{definitions} definition entr(ies) repointed at the probe")
    # 595 run 1 measured: the job hooks have NO direct call sites in the
    # generated sources (0 repointed); entry is indirect (thread start /
    # dispatcher), so table+registrar definition entries are the engagement
    # path. Count those per job target (already-repointed counts too).
    # work849: count actual table/registrar entries only -- a bare
    # declaration (or comment) naming the probe used to satisfy the
    # engagement assertion with the hook still bypassed.
    for filename, entry_re in (("tw2_android_init.cpp", r"\{\s*0[xX][0-9A-Fa-f]+,\s*tw2probe_%s\s*,?\s*\}"),
                               ("tw2_android_register.cpp", r"SetFunction\s*\(\s*0[xX][0-9A-Fa-f]+,\s*tw2probe_%s\s*,?\s*\)")):
        path = root / filename
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        for name in JOB_HOOK_TARGETS:
            # work874: an entry quoted in a comment is not engagement.
            hits = sum(1 for m in re.finditer(entry_re % name, text, re.I)
                       if not is_comment_line(text, m.start()))
            if hits:
                job_calls[name] = job_calls.get(name, 0) + hits
    # 595 engagement assertion: strings-in-.so proved nothing for four builds.
    # The worker entry and the producer copy must have repointed call sites in
    # the generated sources, or the [jobs] hooks are dead again and this build
    # would spend a device test on another undecidable log.
    # Idempotent on a cache-restored tree that a previous run already patched:
    # already-repointed tw2probe_ job calls count as engaged too.
    for path in sorted(root.glob("*.cpp")):
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        # work913: this loop checked only "//", so a probe call quoted in
        # a /* */ comment (or a string) satisfied the job-hook assertion
        # with the hook still bypassed -- the work849/874 masking family
        # in the one place it was not applied.
        # work948: \b -- xtw2probe_sub_...(ctx is a different function
        # and must not satisfy the engagement assertion.
        for m in re.finditer(r"\btw2probe_(sub_[0-9A-Fa-f]+)\s*\(\s*ctx", text):
            if not is_comment_line(text, m.start()):
                engaged.add(m.group(1).lower())
        for name in JOB_HOOK_TARGETS:
            already = sum(1 for m in re.finditer(r"\btw2probe_" + name + r"\s*\(\s*ctx", text, re.I)
                          if not is_comment_line(text, m.start()))
            if already:
                job_calls[name] = max(job_calls.get(name, 0), already)
    print(f"job hook call sites repointed: {job_calls}")
    # work913: only the two job hooks were asserted; any other target
    # with no repointed call site or definition entry (typo, renamed
    # enclosing function) stayed dead with nothing in the log. Warn, do
    # not fail: a target may legitimately have no site in this tree.
    dead = sorted(t for t in targets if t not in engaged)
    if dead:
        print(f"warning: {len(dead)} target(s) with no repointed call site "
              f"or definition entry: {', '.join(dead)}", file=sys.stderr)
    for required in ("sub_82f78458", "sub_82881d50"):
        if job_calls.get(required, 0) < 1:
            print(f"error: no call site or definition entry repointed for job hook {required}; "
                  "the [jobs] hook would not engage", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
