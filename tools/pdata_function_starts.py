#!/usr/bin/env python3
"""Which addresses in this image are real function starts, and which are fragments.

tw2de (2026-12-16). The port calls and hooks guest functions by address. When an
address is not a function start, the call runs a fragment of the middle of some
other function, with registers and a stack frame that function's own prologue
never set up: that is what killed the process at startup for months (see
evidence/address-audit-2026-12-16.md). This tool answers "is this a function
start?" from the image itself instead of by guessing from the port's source.

It reads the .pdata section of the unpacked PE image. Xenon .pdata entries are
big-endian RUNTIME_FUNCTIONs of 8 bytes: BeginAddress, then PrologLen:8 |
FunctionLen:22 | 2 spare bits, then UnwindInfo (not present in the Xenon form).
77,294 records in this title's image.

Getting the image: tools/recomp_xex.py unpacks default.xex the same way (the
retail AES key, the LZX-style block table at 0x2860). Keep the unpacked PE as a
file and point this tool at it.

    # every start, as JSON, for another script
    python3 tools/pdata_function_starts.py image.bin --json starts.json

    # is this address a function start? and if not, which function contains it?
    python3 tools/pdata_function_starts.py image.bin --check 0x82D2C598 0x82D2B518

    # a whole list, one hex address per line (the port's REX_EXTERN/REX_FUNC set)
    python3 tools/pdata_function_starts.py image.bin --from-file addrs.txt

Reading the answer, with the two signals this title needs. .pdata alone is not
enough in either direction: it omits functions the tree does compile (0x82D077A8
is the pixel shader entry, called from two sites, and .pdata counts it inside
0x82D071E8), and it spans code the compiler outlined into separate entries
(0x82D130C8 is called from three sites yet .pdata counts it inside 0x82D12C50).
So:

    START            the address is a .pdata function start: safe to call or hook.
    ENTRY            not in .pdata, but a bl somewhere in the image targets it
                     (the count is printed).
    LEAF?            not in .pdata, no direct callers, but the word there is a
                     prologue (mflr r12 or stwu r1,-N(r1)): reached through a
                     table or a pointer.
    ENTRY-LIKE       not in .pdata, no direct callers, but it sits right after the
                     previous function's return (blr, or a branch to the
                     save/restore-gprlr helpers).
    FRAGMENT         none of the above: this is the fault that cost months. Point
                     the call at the function's start, or leave the call alone.

--check exits 1 when any address is a FRAGMENT, so it can gate a script.
"""

import argparse
import json
import struct
import sys

IMAGE_BASE = 0x82000000


def find_pdata(image):
    """Return (offset, size) of .pdata in an unpacked Xenon PE image."""
    if image[:2] != b"MZ":
        raise SystemExit("not a PE image (no MZ header): this wants the unpacked image, not default.xex")
    e_lfanew = struct.unpack("<I", image[0x3C:0x40])[0]
    if image[e_lfanew:e_lfanew + 4] != b"PE\x00\x00":
        raise SystemExit("no PE signature at e_lfanew")
    num_sections = struct.unpack("<H", image[e_lfanew + 6:e_lfanew + 8])[0]
    optional_size = struct.unpack("<H", image[e_lfanew + 20:e_lfanew + 22])[0]
    table = e_lfanew + 24 + optional_size
    for i in range(num_sections):
        entry = table + i * 40
        name = image[entry:entry + 8].rstrip(b"\x00")
        vsize, vaddr, rsize = struct.unpack("<III", image[entry + 8:entry + 20])
        if name == b".pdata":
            return vaddr, max(vsize, rsize)
    raise SystemExit("no .pdata section in this image")


def count_callers(image, base):
    """How many bl instructions in the image target each address."""
    callers = {}
    total = len(image) // 4 * 4
    for position in range(0, total, 4):
        word = struct.unpack(">I", image[position:position + 4])[0]
        if (word >> 26) != 18:  # primary opcode 18 is bl
            continue
        offset = word & 0x03FFFFFC
        if offset & 0x02000000:
            offset -= 0x04000000
        target = base + position + offset
        callers[target] = callers.get(target, 0) + 1
    return callers


def follows_return(image, address, base, look_back=0x20):
    """True when the words just before the address are a return and/or padding."""
    position = address - base
    for back in range(4, look_back + 4, 4):
        if position - back < 0:
            return False
        word = struct.unpack(">I", image[position - back:position - back + 4])[0]
        if word == 0x4E800020:  # blr
            return True
        if word == 0x00000000:  # padding between functions
            continue
        if (word & 0xFC000000) == 0x48000000:  # b to a save/restore-gprlr helper
            offset = word & 0x03FFFFFC
            if offset & 0x02000000:
                offset -= 0x04000000
            target = base + position - back + offset
            if 0x8286B000 <= target < 0x8286C000:
                return True
        return False
    return False


def read_functions(image, offset, size, base):
    """Sorted [(start, length)] from the big-endian RUNTIME_FUNCTION records."""
    functions = []
    for position in range(offset, min(len(image), offset + size) - 8, 8):
        begin, info = struct.unpack(">II", image[position:position + 8])
        if not (base <= begin < base + len(image)):
            continue
        functions.append((begin, info & 0x003FFFFF))
    functions.sort()
    return functions


def is_prologue(word):
    return word == 0x7D8802A6 or (word >> 16) == 0x9421  # mflr r12 / stwu r1, -N(r1)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", help="the unpacked PE image (see the docstring for how to get it)")
    parser.add_argument("--base", default=hex(IMAGE_BASE), help="image base address (default 0x82000000)")
    parser.add_argument("--check", nargs="*", default=[], help="addresses to classify, e.g. 0x82D2C598")
    parser.add_argument("--from-file", help="a file of addresses, one hex address per line")
    parser.add_argument("--json", help="write every function start to this file as JSON")
    args = parser.parse_args()

    base = int(args.base, 0)
    with open(args.image, "rb") as handle:
        image = handle.read()
    offset, size = find_pdata(image)
    functions = read_functions(image, offset, size, base)
    starts = [function[0] for function in functions]
    print(f"{len(functions)} function starts in .pdata (0x{offset:X}, {size} bytes)", file=sys.stderr)

    if args.json:
        with open(args.json, "w") as handle:
            json.dump(starts, handle)
        print(f"wrote {args.json}", file=sys.stderr)

    addresses = [int(value, 0) for value in args.check]
    if args.from_file:
        with open(args.from_file) as handle:
            addresses += [int(line.strip(), 16) for line in handle if line.strip()]
    if not addresses:
        return 0

    import bisect

    callers = count_callers(image, base)
    fragments = 0
    for address in addresses:
        position = address - base
        word = struct.unpack(">I", image[position:position + 4])[0] if 0 <= position < len(image) - 4 else None
        index = bisect.bisect_right(starts, address) - 1
        containing = functions[index] if index >= 0 else None
        inside = containing is not None and containing[0] == address
        bl_callers = callers.get(address, 0)
        if inside:
            print(f"0x{address:08X}  START       (length 0x{containing[1]:X}, {bl_callers} bl caller(s))")
        elif bl_callers:
            print(f"0x{address:08X}  ENTRY       not in .pdata, but {bl_callers} bl instruction(s) target it"
                  + (f"; .pdata counts it inside 0x{containing[0]:08X}" if containing else ""))
        elif word is not None and is_prologue(word):
            print(f"0x{address:08X}  LEAF?       not in .pdata and no direct callers, but the word there is a prologue")
        elif follows_return(image, address, base):
            print(f"0x{address:08X}  ENTRY-LIKE  not in .pdata and no direct callers, but it follows a return")
        else:
            print(f"0x{address:08X}  FRAGMENT    not in .pdata, no callers, not after a return"
                  + (f"; .pdata counts it inside 0x{containing[0]:08X} (+0x{address - containing[0]:X})" if containing else ""))
            fragments += 1
    return 1 if fragments else 0


if __name__ == "__main__":
    sys.exit(main())
