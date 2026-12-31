#!/usr/bin/env python3
"""Apply the SDK source patches rexglue 0.10.1 needs to build for Android.

CI clones rexglue-sdk at the pinned v0.10.1 commit, and that tree assumes an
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
import bisect
import pathlib
import re
import sys

OLD = (
    "#ifdef __APPLE__\n"
    "// Apple libc++ does not expose clock_time_conversion or clock_cast."
)
NEW = (
    "#if defined(__APPLE__) || defined(__ANDROID__)\n"
    "// Apple and Android NDK libc++ do not expose clock_time_conversion or clock_cast."
)
# work849: anchor to the declaration the guard protects. A bare NEW substring
# in a comment must not report "already applied" over a moved/altered guard,
# and a bare OLD substring must not be patched in a comment instead.
_CONTEXT = "\ntemplate <class, class>\nstruct clock_time_conversion {};"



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


def _code_sites(text, needle):
    """work874: positions of needle in code, not in a // or /* */ comment.

    work849 anchored the chrono/ob patches to their real sites, but a NEW
    block quoted in a comment still reported "already applied" over a
    moved/altered real site (compile-loud for chrono/ob, unlike vsl).
    work913: string/char literals mask the same way (see _MASK_RE).
    """
    sites, start = [], 0
    while True:
        i = text.find(needle, start)
        if i < 0:
            return sites
        if _is_code(text, i):
            sites.append(i)
        start = i + len(needle)


def _last_code(text, needle, end):
    """Last position of needle in code before end, or -1 (work948)."""
    last, start = -1, 0
    while True:
        i = text.find(needle, start, end)
        if i < 0:
            return last
        if _is_code(text, i):
            last = i
        start = i + 1


def _replace_sites(text, sites, old, new):
    for i in reversed(sites):
        text = text[:i] + new + text[i + len(old):]
    return text


def patch(path: pathlib.Path) -> str:
    text = path.read_text(encoding="utf-8", errors="surrogateescape")
    old_sites = _code_sites(text, OLD + _CONTEXT)
    if not old_sites:
        if _code_sites(text, NEW + _CONTEXT):
            return "already applied"
        raise SystemExit(f"{path}: expected block not found; the SDK moved, re-check the patch")
    # work843: a second OLD block must not hide behind the first NEW one.
    path.write_text(_replace_sites(text, old_sites, OLD + _CONTEXT, NEW + _CONTEXT),
                    encoding="utf-8", errors="surrogateescape")
    return "applied"


def patch_ob_u8(path: pathlib.Path) -> str:
    """Drop the u8 prefix on one string literal in xboxkrnl_ob.cpp.

    The SDK writes utf8_starts_with(path, u8"\\\\??\\\\"); with the NDK's libc++
    (char8_t since C++20) that literal is const char8_t[5] and cannot convert to
    std::string_view, which is a hard error rather than a warning. The literal is
    plain ASCII, so dropping the prefix changes nothing about its meaning.
    """
    # work849: full call-site line, so a comment quoting the patched form
    # cannot mask a moved/altered real site (and vice versa).
    old = 'if (rex::string::utf8_starts_with(path, u8"\\\\??\\\\")) {'
    new = 'if (rex::string::utf8_starts_with(path, "\\\\??\\\\")) {'
    text = path.read_text(encoding="utf-8", errors="surrogateescape")
    old_sites = _code_sites(text, old)
    if not old_sites:
        if _code_sites(text, new):
            return "already applied"
        raise SystemExit(f"{path}: expected u8 literal not found; the SDK moved, re-check the patch")
    path.write_text(_replace_sites(text, old_sites, old, new),
                    encoding="utf-8", errors="surrogateescape")
    return "applied"


def patch_vsl_count_byte(path: pathlib.Path) -> str:
    """tw2-825: vsl shift count comes from guest byte 15, host u8[0].

    Generated code stores guest byte g at host u8[15-g] (vspltb perm=15-g,
    vmrg swapped operands, vperm control reversal), so the low 3 bits of
    guest vB byte 15 are host byte 0 -- the byte vslo/vsro already read.
    simde_mm_vsl in intrinsics.h extracted host byte 15 (guest byte 0),
    so a non-splatted count vector shifted by the wrong amount.
    Header-only: generated code recompiles against it, no codegen change.
    """
    old = "int shift = simde_mm_extract_epi8(b, 15) & 0x7;"
    new = "int shift = simde_mm_extract_epi8(b, 0) & 0x7;  // tw2-825 guest byte 15"
    text = path.read_text(encoding="utf-8", errors="surrogateescape")

    def in_vsl(idx: int) -> bool:
        # work849: the count line must sit inside simde_mm_vsl itself. A bare
        # substring elsewhere (comment, another shift helper) must neither
        # be patched nor report "already applied" over the real site.
        # work948: the rfind itself was unmasked, so a comment mentioning
        # simde_mm_vsl( after the real function's closing brace made a
        # helper's count line look like it sat inside simde_mm_vsl.
        return _last_code(text, "simde_mm_vsl(", idx) > _last_code(text, "\n}\n", idx)

    def code_sites(needle: str) -> list:
        # work849/work874: an old/new line quoted in a comment must neither
        # satisfy the count check nor be patched/reported over the real site.
        return _code_sites(text, needle)

    new_sites, old_sites = code_sites(new), code_sites(old)
    if new_sites and not old_sites:
        if len(new_sites) == 1 and in_vsl(new_sites[0]):
            return "already applied"
        raise SystemExit(f"{path}: patched vsl line outside simde_mm_vsl, SDK moved, re-check")
    # work843: new+old together means a second count-byte site exists; patch
    # it too instead of reporting "already applied" over it. More than one
    # remaining old site still fails the count check below.
    if len(old_sites) != 1 or not in_vsl(old_sites[0]):
        raise SystemExit(f"{path}: expected exactly one vsl count line, SDK moved, re-check")
    i = old_sites[0]
    path.write_text(text[:i] + new + text[i + len(old):],
                    encoding="utf-8", errors="surrogateescape")
    return "applied"


def patch_vsr_count_splat(path: pathlib.Path) -> str:
    """tw2-903: vsr shift count is guest byte 15 only, for both host lanes.

    simde_mm_vsr extracted the low 3 bits per 64-bit lane
    (srli_epi64(slli_epi64(b, 61), 61)): lane 0 reads host u8[0] = guest
    byte 15 (correct), lane 1 reads host u8[8] = guest byte 7, so the
    guest high half shifted by the wrong count whenever the count vector
    was not splatted. Splat lane 0's count into lane 1 (shuffle 0x44:
    u32 elems [k, 0, k, 0]). Header-only, same shape as tw2-825 vsl.
    """
    old = "b = simde_mm_srli_epi64(simde_mm_slli_epi64(b, 61), 61);"
    new = ("b = simde_mm_shuffle_epi32(simde_mm_srli_epi64(simde_mm_slli_epi64(b, 61), 61), "
           "0x44);  // tw2-903 splat guest-byte-15 count")
    text = path.read_text(encoding="utf-8", errors="surrogateescape")

    def in_vsr(idx: int) -> bool:
        return _last_code(text, "simde_mm_vsr(", idx) > _last_code(text, "\n}\n", idx)

    new_sites, old_sites = _code_sites(text, new), _code_sites(text, old)
    if new_sites and not old_sites:
        if len(new_sites) == 1 and in_vsr(new_sites[0]):
            return "already applied"
        raise SystemExit(f"{path}: patched vsr line outside simde_mm_vsr, SDK moved, re-check")
    if len(old_sites) != 1 or not in_vsr(old_sites[0]):
        raise SystemExit(f"{path}: expected exactly one vsr count line, SDK moved, re-check")
    i = old_sites[0]
    path.write_text(text[:i] + new + text[i + len(old):],
                    encoding="utf-8", errors="surrogateescape")
    return "applied"


def main() -> int:
    if len(sys.argv) > 2:
        print("usage: rexglue_android.py [sdk-root]", file=sys.stderr)
        return 2
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "upstream/rexglue-sdk")
    header = root / "include/rex/chrono/chrono.h"
    ob = root / "src/kernel/xboxkrnl/xboxkrnl_ob.cpp"
    intrinsics = root / "include/rex/ppc/intrinsics.h"
    for path in (header, ob, intrinsics):
        if not path.is_file():
            print(f"patch: {path} not found", file=sys.stderr)
            return 1
    print(f"patch: {header}: {patch(header)}")
    print(f"patch: {ob}: {patch_ob_u8(ob)}")
    print(f"patch: {intrinsics}: {patch_vsl_count_byte(intrinsics)}")
    print(f"patch: {intrinsics}: vsr903 {patch_vsr_count_splat(intrinsics)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
