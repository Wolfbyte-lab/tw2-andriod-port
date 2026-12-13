#!/usr/bin/env python3
"""Turn a harness fault log into the guest call chain.

The harness prints the guest registers of the thread that launched the guest, which is not
necessarily the thread that faulted, so the register dump alone cannot be trusted to name the
faulting frame. The host stack can: every recompiled guest function is a real host function,
so a return address on the faulting thread's stack resolves, through the debug info, to the
generated source line that called the next one. This script walks that chain and names the
guest function at each step.

Usage: symbolize_fault.py [log] [binary] [generated dir]
"""

import os
import re
import subprocess
import sys

LOG = sys.argv[1] if len(sys.argv) > 1 else "harness.log"
BINARY = sys.argv[2] if len(sys.argv) > 2 else "build/tw2_harness"
GENERATED = sys.argv[3] if len(sys.argv) > 3 else "generated_src"

FUNC_RE = re.compile(r"DEFINE_REX_FUNC\((sub_[0-9A-Fa-f]+)\)")
GUEST_ADDR_RE = re.compile(r"0x([0-9a-fA-F]{6,8})")
LR_RE = re.compile(r"ctx\.lr = 0x([0-9a-fA-F]{8});")

_func_cache = {}
_lines_cache = {}


def lines_of(path):
    if path not in _lines_cache:
        try:
            with open(path, errors="replace") as fh:
                _lines_cache[path] = fh.read().splitlines()
        except OSError:
            _lines_cache[path] = []
    return _lines_cache[path]


def functions_in(path):
    if path not in _func_cache:
        rows = []
        for number, line in enumerate(lines_of(path), 1):
            match = FUNC_RE.search(line)
            if match:
                rows.append((number, match.group(1)))
        _func_cache[path] = rows
    return _func_cache[path]


def enclosing_function(path, line):
    best = None
    for number, name in functions_in(path):
        if number <= line:
            best = (number, name)
        else:
            break
    return best


def guest_return_address(path, line):
    """The guest return address the generated code stores before the call at this line."""
    rows = lines_of(path)
    for back in range(min(line, len(rows)) - 1, max(line - 60, -1), -1):
        match = LR_RE.search(rows[back])
        if match:
            return match.group(1)
    return None


def guest_instruction(path, line):
    """The nearest guest instruction comment at or above this line."""
    rows = lines_of(path)
    for back in range(min(line, len(rows)) - 1, max(line - 60, -1), -1):
        text = rows[back].strip()
        if text.startswith("//") and GUEST_ADDR_RE.search(text):
            return text[:120]
    return None


def describe(offset):
    """addr2line for one offset: (function, file, line) or None."""
    try:
        out = subprocess.run(
            ["addr2line", "-f", "-C", "-e", BINARY, hex(offset)],
            capture_output=True, text=True, check=False,
        ).stdout.splitlines()
    except OSError:
        return None
    if len(out) < 2:
        return None
    function, location = out[0].strip(), out[1].strip()
    if location.startswith("??") or ":" not in location:
        return function, None, None
    path, _, number = location.rpartition(":")
    if not number.isdigit():
        return function, None, None
    return function, path, int(number)


def report_frame(tag, address, base):
    result = describe(address - base)
    if result is None:
        print("%s %016x: no symbols" % (tag, address))
        return None
    function, path, line = result
    if path is None:
        print("%s %016x +0x%x: %s (no source line)" % (tag, address, address - base, function))
        return None
    print("%s %016x +0x%x: %s at %s:%d" % (tag, address, address - base, function, path, line))
    enclosing = enclosing_function(path, line)
    if enclosing:
        print("    guest function: %s" % enclosing[1])
    instruction = guest_instruction(path, line)
    if instruction:
        print("    guest instruction: %s" % instruction)
    lr = guest_return_address(path, line)
    if lr:
        print("    guest return address stored here: 0x%s" % lr)
    return enclosing[1] if enclosing else None


def main():
    try:
        with open(LOG, errors="replace") as fh:
            log = fh.read()
    except OSError as error:
        print("cannot read %s: %s" % (LOG, error))
        return

    match = re.search(r"HARNESS: binary base 0x([0-9a-f]+)", log)
    if not match:
        print("no binary base in the log, nothing to symbolize")
        return
    base = int(match.group(1), 16)
    print("binary base 0x%x" % base)

    fault = re.search(r"HARNESS: FAULT signal=(\d+).*?addr=(\S+) rip=([0-9a-f]+).*?tid=(\d+) guest_tid=(\d+)", log)
    if fault:
        print("fault: signal %s at %s, rip %s, thread %s, guest thread %s" % (
            fault.group(1), fault.group(2), fault.group(3), fault.group(4), fault.group(5)))
        if fault.group(4) != fault.group(5):
            print("note: the guest registers in the log are the launching thread's, not this thread's")

    print()
    print("--- the faulting instruction")
    fault_function = None
    if fault:
        fault_function = report_frame("fault", int(fault.group(3), 16), base)

    print()
    print("--- host frames of the faulting thread")
    chain = []
    for match in re.finditer(r"HARNESS: FAULT stack\[(\d+)\] ([0-9a-f]{16})", log):
        address = int(match.group(2), 16)
        if address < base:
            continue
        name = report_frame("stack[%s]" % match.group(1), address, base)
        if name and (not chain or chain[-1] != name):
            chain.append(name)
    print()
    print("guest chain, innermost first: %s" % (
        " <- ".join([fault_function] + chain) if fault_function else ", ".join(chain) or "nothing"))

    # Who hands this function its first argument: the call sites are what say whether the null
    # was built by the port or read from the game's own data.
    if fault_function:
        print()
        print("--- call sites of %s" % fault_function)
        pattern = fault_function + "(ctx, base)"
        hits = 0
        for root, _dirs, files in os.walk(GENERATED):
            for name in sorted(files):
                if not name.endswith(".cpp"):
                    continue
                path = os.path.join(root, name)
                rows = lines_of(path)
                for number, line in enumerate(rows, 1):
                    if pattern not in line:
                        continue
                    hits += 1
                    if hits > 6:
                        continue
                    caller = enclosing_function(path, number)
                    print("  %s:%d in %s" % (path, number, caller[1] if caller else "?"))
                    for back in range(max(number - 14, 1), number + 1):
                        print("    %s" % rows[back - 1][:150])
        if hits == 0:
            print("  none: the function is only reached indirectly")


if __name__ == "__main__":
    main()
