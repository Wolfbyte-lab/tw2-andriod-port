#!/usr/bin/env python3
"""Repoint stubbed kernel imports at the implementations in src/tw2_import_overrides.cpp.

The generated game sources call the SDK's own kernel hooks through the guest function table that codegen
writes into generated_src/tw2_android_init.cpp, one line per import:

    { 0x833BF664, __imp__IoCompleteRequest },

The archive the APK links answers 44 of this game's 230 imports with a stub, so for those the table entry is
repointed at a function this repository owns. The table is generated fresh (or restored from the CI cache)
on every build, so this runs after codegen and before the native build.

Idempotent: an entry already pointing at the override is left alone, and a second run reports the same
counts. Fails loudly if a name in OVERRIDES is not in the table at all, because that means the import set
changed and the override would silently not apply.

tw2de (2026-12-25, F38): the table/registrar repoint above only reaches INDIRECT calls. A direct
`bl` to an import thunk compiles to a plain C++ call `__imp__Name(ctx, base)` in the generated
recomp sources (rexglue_codegen_branch.py emits exactly that), so it never consults either table:
every device log up to 572 has zero [wait]/[xam]/[gpu] override lines and "last wait none x0" in
every alive sample, although the guest creates its worker pool and parks on waits the whole run.
That also means F37's NtReadFile completion repair and NtYieldExecution pacing would not engage
on device. So for DIRECT_CALLS below, the generated call sites themselves are rewritten to the
override (same shape tw2_entry_probes.py uses for probes). The set is the loading slice only:
F37 IO/yield, the wait/signal/create trace passes that name what the guest parks on, and the
XAM profile/content/save trace passes. Behaviour-changing or hot overrides (ExCreateThread stack
frame, critical sections, Vd*) are deliberately NOT direct-rewritten yet: they have never
engaged on device, so enabling them is its own step with its own test. work831: NetDll_getsockname
IS direct-rewritten -- table-only left its honest failure dead on the direct-call shape the guest
actually uses (host harness: two __imp__NetDll_getsockname STUB lines; device logs: zero [net]),
so the SDK stub's success-with-untouched-buffer was still the answer on that door.
"""

import bisect
import pathlib
import re
import sys

# import name as it appears in the table -> symbol defined in src/tw2_import_overrides.cpp
OVERRIDES = {
    "DbgPrint": "Tw2OvrDbgPrint",
    # tw2de (2026-12-16): RtlAssert, so an assert names itself instead of vanishing.
    #
    # The 03:07 run ends on a tw trap on the render thread with nothing after it, and the SDK answers RtlAssert with
    # REX_EXPORT_STUB - an empty body. The guest's assert therefore runs to completion, prints nothing, and the trap
    # that follows is all the log ever sees. This repoints it at a wrapper that prints the failed expression, the file,
    # the line and the message, then still does nothing, so behaviour is unchanged and the reason becomes visible.
    "RtlAssert": "Tw2OvrRtlAssert",
    # tw2de (2026-12-12, v104): the critical-section path, observed and not changed. The guest's last call inside the
    # device-creation hook is RtlLeaveCriticalSection, and the thread never comes back from it, so these three forward
    # to the SDK functions unchanged and record what the guest handed them.
    "RtlInitializeCriticalSection": "Tw2OvrRtlInitializeCriticalSection",
    "RtlEnterCriticalSection": "Tw2OvrRtlEnterCriticalSection",
    "RtlLeaveCriticalSection": "Tw2OvrRtlLeaveCriticalSection",
    "RtlUpcaseUnicodeChar": "Tw2OvrRtlUpcaseUnicodeChar",
    # tw2de (2026-12-10): pass-through wrappers that name the guest's waits. They call the SDK's own function
    # afterwards, so behaviour is unchanged; what they add is the log line that says which object the guest is
    # parked on, and for how long.
    "KeWaitForSingleObject": "Tw2OvrKeWaitForSingleObject",
    "NtWaitForSingleObjectEx": "Tw2OvrNtWaitForSingleObjectEx",
    "KeWaitForMultipleObjects": "Tw2OvrKeWaitForMultipleObjects",
    "KeDelayExecutionThread": "Tw2OvrKeDelayExecutionThread",
    "XamTaskSchedule": "Tw2OvrXamTaskSchedule",
    "KeSetEvent": "Tw2OvrKeSetEvent",
    "NtSetEvent": "Tw2OvrNtSetEvent",
    "KeResetEvent": "Tw2OvrKeResetEvent",
    "NtClearEvent": "Tw2OvrNtClearEvent",
    "NtReleaseSemaphore": "Tw2OvrNtReleaseSemaphore",
    "NtReleaseMutant": "Tw2OvrNtReleaseMutant",
    "KeInsertQueueApc": "Tw2OvrKeInsertQueueApc",
    "KeInsertQueueDpc": "Tw2OvrKeInsertQueueDpc",
    "XAudioSubmitRenderDriverFrame": "Tw2OvrXAudioSubmitRenderDriverFrame",
    "NtCreateEvent": "Tw2OvrNtCreateEvent",
    "NtCreateSemaphore": "Tw2OvrNtCreateSemaphore",
    "NtCreateMutant": "Tw2OvrNtCreateMutant",
    "ExCreateThread": "Tw2OvrExCreateThread",
    # tw2de (2026-12-10): the display and present path. Most of these are silent no-ops in the SDK, so without a
    # wrapper a guest that stops between config and first frame leaves no line in the log. Each wrapper only names
    # the call and hands it to the SDK function, so behaviour is unchanged.
    "VdSwap": "Tw2OvrVdSwap",
    "VdSetDisplayMode": "Tw2OvrVdSetDisplayMode",
    "VdSetDisplayModeOverride": "Tw2OvrVdSetDisplayModeOverride",
    "VdInitializeEngines": "Tw2OvrVdInitializeEngines",
    "VdShutdownEngines": "Tw2OvrVdShutdownEngines",
    "VdEnableDisableClockGating": "Tw2OvrVdEnableDisableClockGating",
    "VdRetrainEDRAM": "Tw2OvrVdRetrainEDRAM",
    "VdRetrainEDRAMWorker": "Tw2OvrVdRetrainEDRAMWorker",
    "VdIsHSIOTrainingSucceeded": "Tw2OvrVdIsHSIOTrainingSucceeded",
    "VdSetSystemCommandBufferGpuIdentifierAddress": "Tw2OvrVdSetSystemCommandBufferGpuIdentifierAddress",
    "VdSetGraphicsInterruptCallback": "Tw2OvrVdSetGraphicsInterruptCallback",
    "VdCallGraphicsNotificationRoutines": "Tw2OvrVdCallGraphicsNotificationRoutines",
    "VdQueryVideoMode": "Tw2OvrVdQueryVideoMode",
    "VdQueryVideoFlags": "Tw2OvrVdQueryVideoFlags",
    "VdGetCurrentDisplayInformation": "Tw2OvrVdGetCurrentDisplayInformation",
    "VdGetCurrentDisplayGamma": "Tw2OvrVdGetCurrentDisplayGamma",
    "VdPersistDisplay": "Tw2OvrVdPersistDisplay",
    "VdGetSystemCommandBuffer": "Tw2OvrVdGetSystemCommandBuffer",
    "VdInitializeRingBuffer": "Tw2OvrVdInitializeRingBuffer",
    "VdEnableRingBufferRPtrWriteBack": "Tw2OvrVdEnableRingBufferRPtrWriteBack",
    "VdInitializeScalerCommandBuffer": "Tw2OvrVdInitializeScalerCommandBuffer",
    # tw2de (2026-12-13): a stub that reports success without filling its outputs is a lie the
    # caller cannot detect. NetDll_getsockname is the first one replaced by an honest failure;
    # see the note above Tw2OvrNetDll_getsockname in src/tw2_import_overrides.cpp.
    "NetDll_getsockname": "Tw2OvrNetDll_getsockname",
    # tw2de (2026-12-23, batch 3): profile/content/save XAM visibility - pass-through
    # wrappers that log the call, result and completion words (see TW2_XAM_TRACE_PASS).
    # All OPTIONAL below: the guest may not import every one, and a missing table entry
    # must be reported, not fail the build.
    "XamUserGetSigninState": "Tw2OvrXamUserGetSigninState",
    "XamUserGetSigninInfo": "Tw2OvrXamUserGetSigninInfo",
    "XamUserGetXUID": "Tw2OvrXamUserGetXUID",
    "XamUserGetName": "Tw2OvrXamUserGetName",
    "XamUserReadProfileSettings": "Tw2OvrXamUserReadProfileSettings",
    "XamUserWriteProfileSettings": "Tw2OvrXamUserWriteProfileSettings",
    "XamContentCreate": "Tw2OvrXamContentCreate",
    "XamContentCreateEnumerator": "Tw2OvrXamContentCreateEnumerator",
    "XamContentCreateDeviceEnumerator": "Tw2OvrXamContentCreateDeviceEnumerator",
    "XamContentDelete": "Tw2OvrXamContentDelete",
    "XamContentClose": "Tw2OvrXamContentClose",
    "XamContentGetDeviceState": "Tw2OvrXamContentGetDeviceState",
    "XamEnumerate": "Tw2OvrXamEnumerate",
    "XamShowDeviceSelectorUI": "Tw2OvrXamShowDeviceSelectorUI",
    "XamShowSigninUI": "Tw2OvrXamShowSigninUI",
    "XamShowMessageBoxUI": "Tw2OvrXamShowMessageBoxUI",
    "XamNotifyCreateListener": "Tw2OvrXamNotifyCreateListener",
    # F37 (2026-12-25, build 572): async IO completion repair + slow-IO
    # visibility, and NtYieldExecution pacing (src/tw2_real_fix.h).
    # OPTIONAL below: reported, not fatal, if the table lacks one.
    "NtReadFile": "Tw2OvrNtReadFile",
    "NtWriteFile": "Tw2OvrNtWriteFile",
    # 590: the open trace. One capped line per open with the name the guest asked for and the status the kernel gave
    # back, so a run that stops after opening a file can say whether the next open failed or was never issued.
    "NtCreateFile": "Tw2OvrNtCreateFile",
    "NtOpenFile": "Tw2OvrNtOpenFile",
    "NtYieldExecution": "Tw2OvrNtYieldExecution",
    # F39 (2026-12-25, beyond F38): scatter/gather completion parity
    # (same register layout, src/tw2_import_overrides.cpp) and the
    # overlapped-completion read. OPTIONAL below.
    "NtReadFileScatter": "Tw2OvrNtReadFileScatter",
    "NtWriteFileGather": "Tw2OvrNtWriteFileGather",
    "XGetOverlappedResult": "Tw2OvrXGetOverlappedResult",
}

# An entry here is applied when the table has it and reported when it does not, without
# failing the build: the guest reaches some imports through a direct call rather than the
# table, and a missing entry there is a fact to print, not an error to stop for.
OPTIONAL = {
    "NetDll_getsockname",
    "XamUserGetSigninState",
    "XamUserGetSigninInfo",
    "XamUserGetXUID",
    "XamUserGetName",
    "XamUserReadProfileSettings",
    "XamUserWriteProfileSettings",
    "XamContentCreate",
    "XamContentCreateEnumerator",
    "XamContentCreateDeviceEnumerator",
    "XamContentDelete",
    "XamContentClose",
    "XamContentGetDeviceState",
    "XamEnumerate",
    "XamShowDeviceSelectorUI",
    "XamShowSigninUI",
    "XamShowMessageBoxUI",
    "XamNotifyCreateListener",

    # tw2de (2026-12-16): the guest reaches RtlAssert through the registrar, not the init table, so a missing table
    # entry is the expected shape here and not a reason to stop the build.
    "RtlAssert",
    "NtReadFile",
    "NtWriteFile",
    # 590: the open trace. Optional like the IO passes: a title that reaches the file system through the registrar
    # rather than the init table should report the missing entry, not stop the build.
    "NtCreateFile",
    "NtOpenFile",
    "NtYieldExecution",
    "NtReadFileScatter",
    "NtWriteFileGather",
    "XGetOverlappedResult",
}


# Imports whose generated DIRECT call sites are rewritten to the override (F38, see docstring).
DIRECT_CALLS = {
    "NtReadFile", "NtWriteFile", "NtYieldExecution",
    # 590: the open trace has to see direct calls too. The 589 run's opens came through the guest's own stream builder,
    # which reaches the kernel either way, and F38 showed that a direct bl never consults the table - so an open
    # wrapper left table-only would repeat the F38 mistake on exactly the operation we need to see.
    "NtCreateFile", "NtOpenFile",
    # F39: scatter/gather parity; KeInsertQueueApc/XamTaskSchedule were
    # already-linked trace passes F38 left table-only (APC queueing and
    # XAM async scheduling were therefore still invisible on direct
    # calls); XGetOverlappedResult names overlapped completion reads.
    # ExCreateThread stays OUT: stack-frame behaviour change, guards
    # added F39 but enabling it is its own device step.
    "NtReadFileScatter", "NtWriteFileGather",
    "KeInsertQueueApc", "XamTaskSchedule", "XGetOverlappedResult",
    "KeWaitForSingleObject", "NtWaitForSingleObjectEx", "KeWaitForMultipleObjects",
    "KeDelayExecutionThread",
    "KeSetEvent", "NtSetEvent", "KeResetEvent", "NtClearEvent",
    "NtReleaseSemaphore", "NtReleaseMutant",
    "NtCreateEvent", "NtCreateSemaphore", "NtCreateMutant",
    "XamUserGetSigninState", "XamUserGetSigninInfo", "XamUserGetXUID",
    "XamUserGetName", "XamUserReadProfileSettings", "XamUserWriteProfileSettings",
    "XamContentCreate", "XamContentCreateEnumerator",
    "XamContentCreateDeviceEnumerator", "XamContentDelete", "XamContentClose",
    "XamContentGetDeviceState", "XamEnumerate", "XamShowDeviceSelectorUI",
    "XamShowSigninUI", "XamShowMessageBoxUI", "XamNotifyCreateListener",
    # work831: honest-failure getsockname must engage on direct calls too
    # (see docstring); the [net831] first-call log proves engagement.
    "NetDll_getsockname",
}


def _count_code_calls(text, pattern):
    """work849: matches on // comment lines do not count as engagement.

    A comment quoting `Tw2OvrNtReadFile(ctx, base);` used to satisfy the
    NtReadFile gate below and suppress the zero-direct warning while no
    real call site engaged the override.

    work908: block comments count the same way (the work874 _is_code
    test, which this predated): a call shape inside /* */ was counted
    as rewritten engagement, suppressing the zero-direct warning for
    an override with no real call site at all.
    """
    return sum(1 for m in pattern.finditer(text) if _is_code(text, m.start()))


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

# work943: preprocessor-dead regions are not code either. A call shape
# inside #if 0 was counted as engagement (and rewritten), suppressing
# the zero-direct warning for an override with no live call site -- the
# work908 block-comment shape one level up. Only branches provably dead
# under every macro definition are masked: a literal-zero #if/#elif
# branch, and a #elif/#else branch after a provably-taken literal-
# nonzero branch. Anything else (#ifdef, #if EXPR, #if 0 && X) is
# treated as live, so a live call site is never masked by this pass.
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
        # Deadness of the enclosing branch; a directive line itself is
        # dead only when its enclosing branch is.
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


def _has_code_decl(text, symbol):
    return any(_is_code(text, m.start())
               for m in re.finditer(r'extern "C" void ' + re.escape(symbol)
                                    + r"\(PPCContext&", text))


def _sub_code(pattern, repl, text):
    """pattern.subn restricted to code matches; returns (new_text, count)."""
    pieces, last, count = [], 0, 0
    for m in pattern.finditer(text):
        if not _is_code(text, m.start()):
            continue
        pieces.append(text[last:m.start()])
        pieces.append(repl(m))
        last = m.end()
        count += 1
    if not count:
        return text, 0
    pieces.append(text[last:])
    return "".join(pieces), count


def _search_code(pattern, text):
    return any(_is_code(text, m.start()) for m in pattern.finditer(text))


def _first_code_match(pattern, text):
    """First match in code (work943: declaration anchors must not land
    inside a comment or a preprocessor-dead region, where the inserted
    declarations would not declare anything)."""
    for m in pattern.finditer(text):
        if _is_code(text, m.start()):
            return m
    return None


def rewrite_direct_calls(root):
    """Rewrite `__imp__Name(ctx, base)` call sites in generated sources.

    Returns (rewritten, already) dicts name -> count. Declarations
    (`extern "C" void __imp__Name(PPCContext& ctx, uint8_t* base);`), table
    entries and registrar lines carry no `(ctx, base)` call shape and are
    untouched. A declaration for each override used is added after the
    first #include of every file that gains a call.
    """
    rewritten = {}
    already = {}
    for path in sorted(root.rglob("*.cpp")):
        if path.name in ("tw2_android_init.cpp", "tw2_android_register.cpp"):
            continue
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        original = text
        used = []
        for name in sorted(DIRECT_CALLS):
            symbol = OVERRIDES[name]
            # work948: a space before the paren (guest CALL_RE already
            # tolerates it) left the direct call on the SDK stub.
            call = re.compile(r"\b__imp__" + re.escape(name) + r"\s*\(\s*ctx\s*,\s*base\s*\)")
            # work849: count before substituting, on code lines only. The old
            # order counted just-rewritten calls as "already" too (the log
            # double-counted every engagement) and counted comment-quoted
            # call shapes as engaged.
            count = _count_code_calls(text, call)
            done = _count_code_calls(
                text, re.compile(r"\b" + re.escape(symbol) + r"\s*\(\s*ctx\s*,\s*base\s*\)"))
            # work908: code matches only (work874 _sub_code, as the table
            # and registrar passes already do); the plain sub also rewrote
            # call shapes quoted in // and /* */ comments.
            text, _ = _sub_code(call, lambda m, s=symbol: "%s(ctx, base)" % s, text)
            if count:
                rewritten[name] = rewritten.get(name, 0) + count
            if done:
                already[name] = already.get(name, 0) + done
            if count or done:
                # work874: an already-rewritten call whose declaration was
                # lost (partial/cache-restored tree) was left undeclared;
                # entry/guest probes already repair this shape.
                used.append(symbol)
        decls = "".join(
            'extern "C" void %s(PPCContext& ctx, uint8_t* base);\n' % s
            for s in used
            if not _has_code_decl(text, s)
        )
        if decls:
            anchor = _first_code_match(re.compile(r"^#include .*$", re.M), text)
            if not anchor:
                raise SystemExit("%s: no #include to anchor override declarations" % path)
            text = text[: anchor.end()] + "\n\n// tw2de F38: direct-call overrides, src/tw2_import_overrides.cpp\n" + decls + text[anchor.end():]
        if text != original:
            path.write_text(text, encoding="utf-8", errors="surrogateescape")
    return rewritten, already


def self_test():
    import tempfile
    sample = (
        '#include "tw2_android_init.h"\n'
        'extern "C" void __imp__NtReadFile(PPCContext& ctx, uint8_t* base);\n'
        'void sub_1(PPCContext& ctx, uint8_t* base) {\n'
        '  // bl 0x833BF000\n'
        '  __imp__NtReadFile(ctx, base);\n'
        '  __imp__KeWaitForSingleObject(ctx,base);\n'
        '  __imp__NtReadFileScatter(ctx, base);\n'
        '  __imp__KeInsertQueueApc(ctx, base);\n'
        '  __imp__NetDll_getsockname(ctx, base);\n'  # work831
        '  __imp__ExCreateThread(ctx, base);\n'
        '  // __imp__NtWriteFile(ctx, base);\n'  # work849: comment, not a call site
        '  // Tw2OvrNtWriteFile(ctx, base);\n'
        '}\n'
    )
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        (root / "recomp.1.cpp").write_text(sample)
        (root / "tw2_android_init.cpp").write_text(
            "{ 0x833BF000, __imp__NtReadFile },\n")
        rewritten, already = rewrite_direct_calls(root)
        out = (root / "recomp.1.cpp").read_text()
        assert rewritten == {"NtReadFile": 1, "KeWaitForSingleObject": 1, "NtReadFileScatter": 1, "KeInsertQueueApc": 1, "NetDll_getsockname": 1}, rewritten
        assert "Tw2OvrNtReadFile(ctx, base);" in out
        assert "Tw2OvrKeWaitForSingleObject(ctx, base);" in out
        assert "Tw2OvrNetDll_getsockname(ctx, base);" in out  # work831
        assert 'extern "C" void Tw2OvrNetDll_getsockname(PPCContext& ctx, uint8_t* base);' in out
        assert "__imp__ExCreateThread(ctx, base);" in out  # not in DIRECT_CALLS
        # work908: the // comment quoting a call is neither rewritten nor
        # counted (NtWriteFile absent from rewritten/already above).
        assert "// __imp__NtWriteFile(ctx, base);" in out
        assert "// Tw2OvrNtWriteFile(ctx, base);" in out
        assert 'extern "C" void __imp__NtReadFile(PPCContext& ctx, uint8_t* base);' in out
        assert 'extern "C" void Tw2OvrNtReadFile(PPCContext& ctx, uint8_t* base);' in out
        assert (root / "tw2_android_init.cpp").read_text() == "{ 0x833BF000, __imp__NtReadFile },\n"
        # Idempotent: second run rewrites nothing, counts the engaged calls.
        rewritten2, already2 = rewrite_direct_calls(root)
        assert rewritten2 == {}, rewritten2
        assert already2 == {"NtReadFile": 1, "KeWaitForSingleObject": 1, "NtReadFileScatter": 1, "KeInsertQueueApc": 1, "NetDll_getsockname": 1}, already2
        assert (root / "recomp.1.cpp").read_text() == out
    # work908: a call shape only inside a block comment engages nothing:
    # no rewrite, no count, no declaration, file byte-identical.
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample2 = ('#include "tw2_android_init.h"\n'
                   '/*\n__imp__XamEnumerate(ctx, base);\n*/\n')
        (root / "recomp.2.cpp").write_text(sample2)
        rewritten3, already3 = rewrite_direct_calls(root)
        assert rewritten3 == {} and already3 == {}, (rewritten3, already3)
        assert (root / "recomp.2.cpp").read_text() == sample2
    # work913: a call shape inside a string literal engages nothing, and
    # a "//" inside a string does not mask the real call after it.
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample3 = ('#include "tw2_android_init.h"\n'
                   'void f(){ log("__imp__NtReadFile(ctx, base)"); }\n'
                   'void g(){ log("a//b"); __imp__NtWriteFile(ctx, base); }\n')
        (root / "recomp.3.cpp").write_text(sample3)
        rewritten4, already4 = rewrite_direct_calls(root)
        assert rewritten4 == {"NtWriteFile": 1} and already4 == {}, (rewritten4, already4)
        assert 'log("__imp__NtReadFile(ctx, base)")' in (root / "recomp.3.cpp").read_text()
    # work943: a call shape only inside #if 0 engages nothing (no
    # rewrite, no count, no declaration, file byte-identical), while
    # the #else branch of #if 0 and code after a nested conditional
    # inside the dead region are live and do engage.
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample4 = ('#include "tw2_android_init.h"\n'
                   '#if 0\n'
                   '#ifdef FOO\n'
                   '__imp__XamEnumerate(ctx, base);\n'
                   '#endif\n'
                   '#endif\n')
        (root / "recomp.4.cpp").write_text(sample4)
        rewritten5, already5 = rewrite_direct_calls(root)
        assert rewritten5 == {} and already5 == {}, (rewritten5, already5)
        assert (root / "recomp.4.cpp").read_text() == sample4
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample5 = ('/*\n#include "fake.h"\n*/\n'
                   '#if 0\n#include "dead.h"\n#endif\n'
                   '#include "tw2_android_init.h"\n'
                   '#if 0\n'
                   '__imp__XamContentClose(ctx, base);\n'
                   '#else\n'
                   '__imp__XamEnumerate(ctx, base);\n'
                   '#endif\n')
        (root / "recomp.5.cpp").write_text(sample5)
        rewritten6, already6 = rewrite_direct_calls(root)
        out5 = (root / "recomp.5.cpp").read_text()
        assert rewritten6 == {"XamEnumerate": 1} and already6 == {}, (rewritten6, already6)
        assert "__imp__XamContentClose(ctx, base);" in out5  # dead, untouched
        assert "Tw2OvrXamEnumerate(ctx, base);" in out5
        # Declaration anchored after the live include, not in the
        # comment or the dead region.
        assert out5.index('#include "tw2_android_init.h"') < \
            out5.index('extern "C" void Tw2OvrXamEnumerate')
    # work948: octal literal conditions are live branches, not a crash
    # (#if 010), and a space before the call paren still engages.
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample6 = ('#include "tw2_android_init.h"\n'
                   '#if 010\n'
                   '__imp__NtReadFile (ctx, base);\n'
                   '#endif\n')
        (root / "recomp.6.cpp").write_text(sample6)
        rewritten7, already7 = rewrite_direct_calls(root)
        assert rewritten7 == {"NtReadFile": 1} and already7 == {}, (rewritten7, already7)
    # work977: #ifdef/#elif 1 proves a branch taken; #else call dead.
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample7 = ('#include "tw2_android_init.h"\n'
                   '#ifdef FOO\n'
                   '__imp__NtReadFile(ctx, base);\n'
                   '#elif 1\n'
                   '__imp__NtWriteFile(ctx, base);\n'
                   '#else\n'
                   '__imp__NetDll_getsockname(ctx, base);\n'
                   '#endif\n')
        (root / "recomp.7.cpp").write_text(sample7)
        rewritten8, already8 = rewrite_direct_calls(root)
        out7 = (root / "recomp.7.cpp").read_text()
        assert rewritten8 == {"NtReadFile": 1, "NtWriteFile": 1} and already8 == {}, (rewritten8, already8)
        assert "__imp__NetDll_getsockname(ctx, base);" in out7
        assert "Tw2OvrNetDll_getsockname" not in out7
    # work977: multi-char literals, spliced comment, hidden directive.
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        sample8 = ('#include "tw2_android_init.h"\n'
                   "int a = '//'; __imp__XamEnumerate(ctx, base);\n"
                   "int b = L'/*'; __imp__XamContentClose(ctx, base); /* y */\n"
                   "int c = 1'000'000; __imp__NtReadFile(ctx, base);\n"
                   '// note \\\n'
                   '__imp__NtWriteFile(ctx, base);\n'
                   '/*x*/ #if 0\n'
                   '__imp__XamUserGetName(ctx, base);\n'
                   '#endif\n')
        (root / "recomp.8.cpp").write_text(sample8)
        rewritten9, already9 = rewrite_direct_calls(root)
        assert rewritten9 == {"XamEnumerate": 1, "XamContentClose": 1,
                              "NtReadFile": 1}, rewritten9
        assert already9 == {}, already9
    print("self-test ok: direct-call rewrite, declarations, idempotence")
    return 0


def main(argv):
    if len(argv) > 2:
        print("usage: tw2_import_overrides.py [generated_src | --self-test]", file=sys.stderr)
        return 2
    if len(argv) > 1 and argv[1] == "--self-test":
        return self_test()
    root = pathlib.Path(argv[1] if len(argv) > 1 else "generated_src")
    init = root / "tw2_android_init.cpp"
    if not init.is_file():
        print(f"error: {init} is missing; codegen did not produce it", file=sys.stderr)
        return 1

    text = init.read_text(encoding="utf-8", errors="surrogateescape")
    original = text
    repointed = []
    already = []
    missing = []

    for name, symbol in OVERRIDES.items():
        # work913: trailing comma inside the braces, as tw2_guest_probes
        # TABLE_ENTRY already tolerates; without it a non-optional import
        # failed the build as "missing" and an optional one silently
        # never engaged.
        # work948: 0X addresses are the same entry.
        stub = re.compile(r"\{\s*(0[xX][0-9A-Fa-f]+),\s*__imp__" + re.escape(name) + r"\s*,?\s*\}")
        ours = re.compile(r"\{\s*(0[xX][0-9A-Fa-f]+),\s*" + re.escape(symbol) + r"\s*,?\s*\}")
        new_text, count = _sub_code(stub, lambda m: "{ %s, %s }" % (m.group(1), symbol), text)
        if count == 0 and _search_code(ours, text):
            already.append(name)
            continue
        if count == 0:
            if name in OPTIONAL:
                print(f"note: no table entry for {name}; it is not dispatched through the table here")
            else:
                missing.append(name)
            continue
        text = new_text
        repointed.append((name, symbol, count))

    if missing:
        print(
            "error: no table entry for " + ", ".join(missing) + " in " + str(init),
            file=sys.stderr,
        )
        return 1

    # work874: already-repointed entries get missing declarations repaired
    # too, not only entries repointed by this run.
    table_symbols = [symbol for _, symbol, _ in repointed] + [OVERRIDES[n] for n in already]
    decls = "".join(
        f'extern "C" void {symbol}(PPCContext& ctx, uint8_t* base);\n'
        for symbol in table_symbols
        if not _has_code_decl(text, symbol)
    )
    if repointed or decls:
        # Declare the overrides where the table can see them: the generated header brings in PPCContext,
        # and the table entries are plain function pointers.
        anchor = '#include "tw2_android_init.h"'
        anchor_match = _first_code_match(re.compile(re.escape(anchor)), text)
        if decls and not anchor_match:
            print(f"error: {init} has no {anchor} line to anchor the declarations", file=sys.stderr)
            return 1
        if decls:
            text = (text[:anchor_match.end()]
                    + "\n\n// tw2de: implemented in src/tw2_import_overrides.cpp\n" + decls
                    + text[anchor_match.end():])
        init.write_text(text, encoding="utf-8", errors="surrogateescape")

    # tw2de (2026-12-10): the table in tw2_android_init.cpp is only one of the two places codegen maps an import
    # address to a function. tw2_android_register.cpp registers the same addresses through the module registrar,
    # and that is the mapping a guest call is dispatched through: v75's log shows the guest creating five threads
    # with ExCreateThread and reaching the SDK's own implementation, while the override's own log line (same
    # writer, same file) never appeared. Both files are repointed here so neither can shadow the other.
    reg = root / "tw2_android_register.cpp"
    if reg.is_file():
        rtext = reg.read_text(encoding="utf-8", errors="surrogateescape")
        reg_repointed = []
        reg_already = []
        reg_missing = []
        for name, symbol in OVERRIDES.items():
            # work913: trailing comma, and a bare SetFunction (the shape
            # tw2_guest_probes REGISTRAR_ENTRY accepts); either used to
            # leave the registrar entry on the SDK stub with only a
            # "missing" warning while the table entry was repointed.
            # work948: space before SetFunction's paren / 0X address.
            stub = re.compile(
                r"((?:registrar->)?SetFunction\s*\(\s*0[xX][0-9A-Fa-f]+,\s*)__imp__" + re.escape(name) + r"(\s*,?\s*\))"
            )
            new_rtext, rcount = _sub_code(stub, lambda m: m.group(1) + symbol + m.group(2), rtext)
            if rcount == 0:
                # work843: only missing if neither stub nor ours is present;
                # a stub beside ours was repointed above, not masked by it.
                if _search_code(re.compile(r"(?:registrar->)?SetFunction\s*\(\s*0[xX][0-9A-Fa-f]+,\s*" + re.escape(symbol) + r"\s*,?\s*\)"), rtext):
                    reg_already.append(symbol)
                else:
                    reg_missing.append(name)
                continue
            rtext = new_rtext
            reg_repointed.append((name, symbol, rcount))
        decls = "".join(
            f'extern "C" void {symbol}(PPCContext& ctx, uint8_t* base);\n'
            for symbol in [s for _, s, _ in reg_repointed] + reg_already
            if not _has_code_decl(rtext, symbol)
        )
        if reg_repointed or decls:
            anchor = '#include "tw2_android_init.h"'
            anchor_match = _first_code_match(re.compile(re.escape(anchor)), rtext)
            if decls and not anchor_match:
                print(f"error: {reg} has no {anchor} line to anchor the declarations", file=sys.stderr)
                return 1
            if decls:
                rtext = (rtext[:anchor_match.end()]
                         + "\n\n// tw2de: implemented in src/tw2_import_overrides.cpp\n" + decls
                         + rtext[anchor_match.end():])
            reg.write_text(rtext, encoding="utf-8", errors="surrogateescape")
        for name, symbol, count in reg_repointed:
            print(f"registrar: repointed {name} -> {symbol} ({count})")
        if reg_missing:
            print("warning: no registrar entry for " + ", ".join(reg_missing), file=sys.stderr)
        print(f"registrar: {len(reg_repointed)} repointed, {len(reg_missing)} missing")
    else:
        print(f"warning: {reg} is missing; only the init table was repointed", file=sys.stderr)

    for name, symbol, count in repointed:
        print(f"repointed {name} -> {symbol} ({count} entr{'y' if count == 1 else 'ies'})")
    for name in already:
        print(f"already repointed {name}")
    print(f"{len(repointed)} repointed, {len(already)} already, 0 missing in {init}")
    if text == original:
        print("no change")
    # F38: direct call sites (see docstring). Fail loudly if the F37 IO
    # wrapper would still not engage: silence here is the 572 stall shape.
    # work849: direct_already, not already -- the table pass's `already`
    # list above must not be shadowed by this dict. Counts are now
    # pre-substitution, so engagement is rewritten + already.
    rewritten, direct_already = rewrite_direct_calls(root)
    for name in sorted(set(rewritten) | set(direct_already)):
        print("direct calls: %s -> %s (%d rewritten, %d already)"
              % (name, OVERRIDES[name], rewritten.get(name, 0), direct_already.get(name, 0)))
    # work843: a DIRECT_CALLS name with no call site at all was silently
    # absent from the log; name them so a dead override is visible.
    zero_direct = sorted(n for n in DIRECT_CALLS
                         if rewritten.get(n, 0) + direct_already.get(n, 0) == 0)
    if zero_direct:
        print("warning: no direct call sites for " + ", ".join(zero_direct)
              + "; those overrides engage only through the table/registrar, if at all",
              file=sys.stderr)
    if rewritten.get("NtReadFile", 0) + direct_already.get("NtReadFile", 0) == 0:
        print("error: no direct NtReadFile call sites rewritten or present; "
              "the F37 completion repair would not engage", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
