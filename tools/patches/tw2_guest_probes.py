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


def load_targets():
    names = set()
    for line in TARGETS_FILE.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        names.add(line.split()[0].lower())
    return names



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
        decls = "".join(
            f'extern "C" void tw2probe_{n}(PPCContext& ctx, uint8_t* base);\n' for n in sorted(used)
        )
        anchor = re.search(r'^#include .*$', new_text, re.M)
        if not anchor:
            print(f"error: {path} has no #include line to anchor the probe declarations", file=sys.stderr)
            return -1
        block = "\n// tw2de (2026-12-10): definition probes, tools/patches/tw2_guest_probes.py\n" + decls
        if "definition probes" not in new_text:
            new_text = new_text[: anchor.end()] + block + new_text[anchor.end():]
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
    for path in sorted(root.glob("*.cpp")):
        text = path.read_text(encoding="utf-8", errors="surrogateescape")
        if "tw2probe_" in text:
            continue
        defs = [(m.start(), m.group(1)) for m in DEF_RE.finditer(text)]
        if not defs:
            continue
        starts = [d[0] for d in defs]
        edits = []
        used = []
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
            edits.append((m.start(), name))
            used.append(name)
        if not edits:
            continue
        pieces = []
        last = 0
        for pos, name in edits:
            pieces.append(text[last:pos])
            pieces.append("tw2probe_" + name)
            last = pos + len(name)
        pieces.append(text[last:])
        new_text = "".join(pieces)

        decls = "".join(
            f'extern "C" void tw2probe_{n}(PPCContext& ctx, uint8_t* base);\n' for n in sorted(set(used))
        )
        include = re.search(r"^#include .*$", new_text, re.M)
        if not include:
            print(f"error: {path} has no #include line to anchor the declarations", file=sys.stderr)
            return 1
        block = "\n// tw2de (2026-12-10): call-site probes, tools/patches/tw2_guest_probes.py\n" + decls
        new_text = new_text[: include.end()] + block + new_text[include.end():]

        path.write_text(new_text, encoding="utf-8", errors="surrogateescape")
        files_changed += 1
        calls_repointed += len(edits)
        print(f"{path.name}: {len(edits)} call site(s) to {len(set(used))} function(s)")

    print(f"{calls_repointed} call site(s) repointed in {files_changed} file(s)")

    definitions = repoint_definitions(root, targets)
    if definitions < 0:
        return 1
    print(f"{definitions} definition entr(ies) repointed at the probe")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
