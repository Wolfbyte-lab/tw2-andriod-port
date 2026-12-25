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


def load_targets():
    names = set()
    for line in TARGETS_FILE.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        names.add(line.split()[0].lower())
    return names



# tw2de (2026-12-17): the declarations a generated file needs for the probes it now names, added only for the names it
# does not already declare. The generated tree is restored from a cache that already carries the marker comment from
# earlier runs, and the old code skipped the whole block when the marker was there, so a probe added later was
# referenced by the address table and never declared (tw2_android_init.cpp: "use of undeclared identifier
# tw2probe_sub_828ABB90"). This adds the missing ones whatever the marker says.
DECL_RE = re.compile(r'extern "C" void (tw2probe_[A-Za-z0-9_]+)\(PPCContext&, uint8_t\*\);')


def add_decls(text, names, marker, comment):
    have = {m.group(1) for m in DECL_RE.finditer(text)}
    missing = [n for n in sorted(names) if n not in have]
    if not missing:
        return text
    anchor = re.search(r"^#include .*$", text, re.M)
    if not anchor:
        return None
    head = ("\n" if marker in text
            else f"\n// tw2de (2026-12-10): {comment}, tools/patches/tw2_guest_probes.py\n")
    block = head + "".join(f'extern "C" void {n}(PPCContext& ctx, uint8_t* base);\n' for n in missing)
    return text[: anchor.end()] + block + text[anchor.end():]


TABLE_ENTRY = re.compile(r"\{\s*0x([0-9A-Fa-f]+),\s*([A-Za-z0-9_]+)\s*\}")
REGISTRAR_ENTRY = re.compile(r"SetFunction\(0x([0-9A-Fa-f]+),\s*([A-Za-z0-9_]+)\)")


def repoint_definitions(root, targets):
    """Point the address table and the registrar at the probe, so indirect entry is covered too.

    The call-site pass only reaches calls the recompiler emitted as a direct call to the symbol. A guest function
    entered through a function pointer, a vtable or the module's own dispatch table is never seen that way, so for
    those the probe would stay silent. Both the address->function table and the registrar are generated, so pointing
    their entry at the probe covers indirect entry; the probe still calls the original symbol, so the guest body runs
    exactly once either way.
    """
    changed = 0
    used = set()
    for filename, pattern in (("tw2_android_init.cpp", TABLE_ENTRY),
                              ("tw2_android_register.cpp", REGISTRAR_ENTRY)):
        path = root / filename
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        out = []
        last = 0
        hits = 0
        for m in pattern.finditer(text):
            name = m.group(2)
            # 595: a job hook's table entry may point at __imp__sub_* (the body),
            # bypassing the hook on indirect entry too; repoint those as well.
            if name.startswith("__imp__") and name[7:].lower() in JOB_HOOK_TARGETS:
                name = name[7:]
            if name.lower() not in targets:
                continue
            start, end = m.span(2)
            out.append(text[last:start])
            out.append("tw2probe_" + name)
            last = end
            used.add(name)
            hits += 1
        if not out:
            continue
        out.append(text[last:])
        new_text = "".join(out)
        declared = add_decls(new_text, ["tw2probe_" + n for n in used], "definition probes", "definition probes")
        if declared is None:
            print(f"error: {path} has no #include line to anchor the probe declarations", file=sys.stderr)
            return -1
        new_text = declared
        path.write_text(new_text, encoding="utf-8", errors="surrogateescape")
        changed += hits
    return changed


def main(argv):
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
        defs = [(m.start(), m.group(1)) for m in DEF_RE.finditer(text)]
        if not defs:
            continue
        starts = [d[0] for d in defs]
        edits = []
        used = []
        # 595: __imp__ direct calls to the job hooks (see JOB_HOOK_TARGETS).
        for m in IMP_CALL_RE.finditer(text):
            name = m.group(1)
            if name.lower() not in JOB_HOOK_TARGETS:
                continue
            i = bisect.bisect_right(starts, m.start()) - 1
            enclosing = defs[i][1] if i >= 0 else None
            if enclosing is not None and enclosing.lower() == name.lower():
                continue
            edits.append((m.start(), "__imp__" + name, name))
            used.append(name)
        for m in CALL_RE.finditer(text):
            name = m.group(1)
            if name.lower() not in targets:
                continue
            i = bisect.bisect_right(starts, m.start()) - 1
            enclosing = defs[i][1] if i >= 0 else None
            # A recursive call inside the function's own body stays a plain call: the probe would otherwise
            # re-enter itself on every level.
            if enclosing is not None and enclosing.lower() == name.lower():
                continue
            edits.append((m.start(), name, name))
            used.append(name)
        if not edits:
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

        declared = add_decls(new_text, ["tw2probe_" + n for n in used], "call-site probes", "call-site probes")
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

    definitions = repoint_definitions(root, targets)
    if definitions < 0:
        return 1
    print(f"{definitions} definition entr(ies) repointed at the probe")
    # 595 run 1 measured: the job hooks have NO direct call sites in the
    # generated sources (0 repointed); entry is indirect (thread start /
    # dispatcher), so table+registrar definition entries are the engagement
    # path. Count those per job target (already-repointed counts too).
    for filename in ("tw2_android_init.cpp", "tw2_android_register.cpp"):
        path = root / filename
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        for name in JOB_HOOK_TARGETS:
            hits = len(re.findall(r"tw2probe_" + name + r"\b", text, re.I))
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
        for name in JOB_HOOK_TARGETS:
            already = len(re.findall(r"tw2probe_" + name + r"\s*\(\s*ctx", text, re.I))
            if already:
                job_calls[name] = max(job_calls.get(name, 0), already)
    print(f"job hook call sites repointed: {job_calls}")
    for required in ("sub_82f78458", "sub_82881d50"):
        if job_calls.get(required, 0) < 1:
            print(f"error: no call site or definition entry repointed for job hook {required}; "
                  "the [jobs] hook would not engage", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
