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
frame, critical sections, Vd*, NetDll) are deliberately NOT direct-rewritten yet: they have never
engaged on device, so enabling them is its own step with its own test.
"""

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
}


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
            call = re.compile(r"\b__imp__" + re.escape(name) + r"\(\s*ctx\s*,\s*base\s*\)")
            text, count = call.subn("%s(ctx, base)" % symbol, text)
            if count:
                rewritten[name] = rewritten.get(name, 0) + count
                used.append(symbol)
            done = len(re.findall(r"\b" + re.escape(symbol) + r"\(\s*ctx\s*,\s*base\s*\)", text))
            if done:
                already[name] = already.get(name, 0) + done
        if text == original:
            continue
        decls = "".join(
            'extern "C" void %s(PPCContext& ctx, uint8_t* base);\n' % s
            for s in used
            if ('void %s(PPCContext&' % s) not in text
        )
        if decls:
            anchor = re.search(r"^#include .*$", text, re.M)
            if not anchor:
                raise SystemExit("%s: no #include to anchor override declarations" % path)
            text = text[: anchor.end()] + "\n\n// tw2de F38: direct-call overrides, src/tw2_import_overrides.cpp\n" + decls + text[anchor.end():]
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
        '  __imp__ExCreateThread(ctx, base);\n'
        '}\n'
    )
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td)
        (root / "recomp.1.cpp").write_text(sample)
        (root / "tw2_android_init.cpp").write_text(
            "{ 0x833BF000, __imp__NtReadFile },\n")
        rewritten, already = rewrite_direct_calls(root)
        out = (root / "recomp.1.cpp").read_text()
        assert rewritten == {"NtReadFile": 1, "KeWaitForSingleObject": 1, "NtReadFileScatter": 1, "KeInsertQueueApc": 1}, rewritten
        assert "Tw2OvrNtReadFile(ctx, base);" in out
        assert "Tw2OvrKeWaitForSingleObject(ctx, base);" in out
        assert "__imp__ExCreateThread(ctx, base);" in out  # not in DIRECT_CALLS
        assert 'extern "C" void __imp__NtReadFile(PPCContext& ctx, uint8_t* base);' in out
        assert 'extern "C" void Tw2OvrNtReadFile(PPCContext& ctx, uint8_t* base);' in out
        assert (root / "tw2_android_init.cpp").read_text() == "{ 0x833BF000, __imp__NtReadFile },\n"
        # Idempotent: second run rewrites nothing, counts the engaged calls.
        rewritten2, already2 = rewrite_direct_calls(root)
        assert rewritten2 == {}, rewritten2
        assert already2 == {"NtReadFile": 1, "KeWaitForSingleObject": 1, "NtReadFileScatter": 1, "KeInsertQueueApc": 1}, already2
        assert (root / "recomp.1.cpp").read_text() == out
    print("self-test ok: direct-call rewrite, declarations, idempotence")
    return 0


def main(argv):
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
        stub = re.compile(r"\{\s*(0x[0-9A-Fa-f]+),\s*__imp__" + re.escape(name) + r"\s*\}")
        ours = re.compile(r"\{\s*(0x[0-9A-Fa-f]+),\s*" + re.escape(symbol) + r"\s*\}")
        if ours.search(text):
            already.append(name)
            continue
        new_text, count = stub.subn(lambda m: "{ %s, %s }" % (m.group(1), symbol), text)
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

    if repointed:
        # Declare the overrides where the table can see them: the generated header brings in PPCContext,
        # and the table entries are plain function pointers.
        anchor = '#include "tw2_android_init.h"'
        if anchor not in text:
            print(f"error: {init} has no {anchor} line to anchor the declarations", file=sys.stderr)
            return 1
        decls = "".join(
            f'extern "C" void {symbol}(PPCContext& ctx, uint8_t* base);\n'
            for _, symbol, _ in repointed
        )
        text = text.replace(anchor, anchor + "\n\n// tw2de: implemented in src/tw2_import_overrides.cpp\n" + decls, 1)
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
        reg_missing = []
        for name, symbol in OVERRIDES.items():
            ours = re.compile(r"registrar->SetFunction\(\s*0x[0-9A-Fa-f]+,\s*" + re.escape(symbol) + r"\s*\)")
            if ours.search(rtext):
                continue
            stub = re.compile(
                r"(registrar->SetFunction\(\s*0x[0-9A-Fa-f]+,\s*)__imp__" + re.escape(name) + r"(\s*\))"
            )
            new_rtext, rcount = stub.subn(lambda m: m.group(1) + symbol + m.group(2), rtext)
            if rcount == 0:
                reg_missing.append(name)
                continue
            rtext = new_rtext
            reg_repointed.append((name, symbol, rcount))
        if reg_repointed:
            anchor = '#include "tw2_android_init.h"'
            if anchor not in rtext:
                print(f"error: {reg} has no {anchor} line to anchor the declarations", file=sys.stderr)
                return 1
            decls = "".join(
                f'extern "C" void {symbol}(PPCContext& ctx, uint8_t* base);\n'
                for _, symbol, _ in reg_repointed
            )
            rtext = rtext.replace(
                anchor, anchor + "\n\n// tw2de: implemented in src/tw2_import_overrides.cpp\n" + decls, 1
            )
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
    rewritten, already = rewrite_direct_calls(root)
    for name in sorted(set(rewritten) | set(already)):
        print("direct calls: %s -> %s (%d rewritten, %d already)"
              % (name, OVERRIDES[name], rewritten.get(name, 0), already.get(name, 0)))
    if already.get("NtReadFile", 0) == 0:
        print("error: no direct NtReadFile call sites rewritten or present; "
              "the F37 completion repair would not engage", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
