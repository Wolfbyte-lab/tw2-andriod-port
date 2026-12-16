"""Print manifest entries for the vtable targets the image's .pdata does not describe.

The guest calls its own virtual methods through tables in the image, and a call lands on the address in the table. If
.pdata does not declare that address, the codegen never emits it, the generated function table has no entry for it, and
the call falls through to the miss resolver: 0x82D78B80 was one (slot 27 of the vtable at 0x82178D08), and the 01:02
run named three more. One pass over the image finds them all instead of one per build.

How a candidate is chosen: a vtable is a run of consecutive 4-byte pointers into the code range, so only words inside a
run of at least SIX such pointers are considered, and only when the address is not already a .pdata function start. A
random data word that happens to look like a code address almost never sits in a run of six.

Output is TOML for the manifest's [entrypoint.functions] table, one entry per line, preceded by a comment naming the run
it was found in. Nothing is written to stdout that is not TOML or a comment, so the caller can append it directly.
"""

import struct
import sys

import recomp_xex

CODE_LO = 0x82340000
CODE_HI = 0x833C4CEC
RUN_MIN = 6
MAX_ENTRIES = 60


def decompressed_image(xex_bytes):
    """The flat image the XEX decompresses to. Same block walk as recomp_xex.extract_pdata_functions_from_xex."""
    if len(xex_bytes) < 0x100 or xex_bytes[:4] != b"XEX2":
        return None
    pe_offset = struct.unpack(">I", xex_bytes[8:12])[0]
    sec_offset = struct.unpack(">I", xex_bytes[16:20])[0]
    hdr_count = struct.unpack(">I", xex_bytes[20:24])[0]
    enc_type = 0
    comp_type = 0
    fmt_offset = 0
    cursor = 24
    for _ in range(hdr_count):
        if cursor + 8 > len(xex_bytes):
            break
        key, val = struct.unpack(">II", xex_bytes[cursor:cursor + 8])
        cursor += 8
        if key == 0x000003FF and val + 8 <= len(xex_bytes):
            fmt_offset = val
            enc_type, comp_type = struct.unpack(">HH", xex_bytes[val + 4:val + 8])
    retail_key = bytes.fromhex("20B185A59D28FDC340583FBB0896BF91")
    session_key = b"\x00" * 16
    if enc_type == 1 and sec_offset + 0x160 <= len(xex_bytes):
        session_key = recomp_xex.aes_cbc_decrypt(retail_key, b"\x00" * 16, xex_bytes[sec_offset + 0x150:sec_offset + 0x160])
    image = bytearray()
    if comp_type != 1 or fmt_offset + 8 > len(xex_bytes) or pe_offset >= len(xex_bytes):
        return None
    fmt_size = struct.unpack(">I", xex_bytes[fmt_offset:fmt_offset + 4])[0]
    blk_cur = fmt_offset + 8
    blk_end = min(len(xex_bytes), fmt_offset + fmt_size)
    src_cur = pe_offset
    iv = b"\x00" * 16
    while blk_cur + 8 <= blk_end:
        data_sz, zero_sz = struct.unpack(">II", xex_bytes[blk_cur:blk_cur + 8])
        blk_cur += 8
        if data_sz > 0 and src_cur + data_sz <= len(xex_bytes):
            chunk = xex_bytes[src_cur:src_cur + data_sz]
            if enc_type == 1 and (data_sz % 16) == 0:
                image.extend(recomp_xex.aes_cbc_decrypt(session_key, iv, chunk))
                iv = chunk[-16:]
            else:
                image.extend(chunk)
            src_cur += data_sz
        if zero_sz > 0:
            image.extend(b"\x00" * zero_sz)
    return bytes(image)


def pe_sections(image):
    """(virtual address, size, file offset) for every PE section, so a virtual address can be read from the image."""
    if len(image) < 0x100 or image[:2] != b"MZ":
        return []
    e_lfanew = struct.unpack("<I", image[0x3C:0x40])[0]
    if image[e_lfanew:e_lfanew + 4] != b"PE\x00\x00":
        return []
    num_sec = struct.unpack("<H", image[e_lfanew + 6:e_lfanew + 8])[0]
    opt_sz = struct.unpack("<H", image[e_lfanew + 20:e_lfanew + 22])[0]
    table = e_lfanew + 24 + opt_sz
    out = []
    for i in range(num_sec):
        off = table + i * 40
        if off + 40 > len(image):
            break
        name = image[off:off + 8].rstrip(b"\x00")
        vsize, vaddr, rsize, raw = struct.unpack("<IIII", image[off + 8:off + 24])
        out.append((name, vaddr, max(vsize, rsize), raw))
    return out


def pdata_extents(image):
    """(begin, end) for every .pdata record, so a target inside a known function can be told from one in a gap.

    Xbox 360 RUNTIME_FUNCTION is (BeginAddress, PrologLen:8 | FunctionLen:22). Only the begins were parsed before, and
    that is what made the first version of this scan useless: a jump table's entries are code addresses inside a
    function, so every one of them looked like an undeclared function start. With the extents, a candidate that falls
    inside a declared function is dropped, which is exactly the .pdata gap test the manifest entry for 0x82D78B80
    passed by hand.
    """
    out = []
    if len(image) < 0x100 or image[:2] != b"MZ":
        return out
    e_lfanew = struct.unpack("<I", image[0x3C:0x40])[0]
    if image[e_lfanew:e_lfanew + 4] != b"PE\x00\x00":
        return out
    num_sec = struct.unpack("<H", image[e_lfanew + 6:e_lfanew + 8])[0]
    opt_sz = struct.unpack("<H", image[e_lfanew + 20:e_lfanew + 22])[0]
    table = e_lfanew + 24 + opt_sz
    for i in range(num_sec):
        off = table + i * 40
        if off + 40 > len(image):
            break
        name = image[off:off + 8].rstrip(b"\x00")
        if name != b".pdata":
            continue
        vsize, vaddr, rsize, raw = struct.unpack("<IIII", image[off + 8:off + 24])
        end = min(len(image), raw + max(vsize, rsize))
        for p in range(raw, end - 7, 8):
            begin = struct.unpack(">I", image[p:p + 4])[0]
            packed = struct.unpack(">I", image[p + 4:p + 8])[0]
            if not (0x82000000 <= begin < 0x84000000):
                continue
            for length in ((packed >> 8) & 0x3FFFFF, packed & 0x3FFFFF):
                if 0 < length < 0x100000:
                    out.append((begin, begin + length))
    return out


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "game_bin/default.xex"
    with open(path, "rb") as f:
        xex = f.read()
    print("# scan: reading .pdata", file=sys.stderr)
    starts = set(recomp_xex.extract_pdata_functions_from_xex(xex))
    image = decompressed_image(xex)
    if not image:
        print("# scan: could not decompress the image; no entries added", file=sys.stderr)
        return 0
    print("# scan: image %d bytes" % len(image), file=sys.stderr)
    # The RUNTIME_FUNCTION bit order is not documented anywhere this port can check, and the first attempt read the
    # length field out of the wrong bits: 77,295 records covering 3.9 MB of a 17.3 MB .text section. Both readings are
    # computed here and the one that covers the code section wins, so the scan cannot quietly work from extents that
    # are four times too small.
    raw_extents = pdata_extents(image)
    by_shift = sorted((b, e) for i, (b, e) in enumerate(raw_extents) if i % 2 == 0)
    by_mask = sorted((b, e) for i, (b, e) in enumerate(raw_extents) if i % 2 == 1)
    text_size = 0
    for name, vaddr, size, _ in pe_sections(image):
        if name == b".text":
            text_size = size
    cov_shift = sum(e - b for b, e in by_shift)
    cov_mask = sum(e - b for b, e in by_mask)
    print("# scan: .text is %d bytes; length field as (packed>>8)&0x3FFFFF covers %d, as packed&0x3FFFFF covers %d"
          % (text_size, cov_shift, cov_mask), file=sys.stderr)
    extents = by_mask if cov_mask > cov_shift else by_shift
    print("# scan: %d extents used, %d bytes covered" % (len(extents), max(cov_shift, cov_mask)), file=sys.stderr)

    def covered(addr):
        # Binary search would be nicer; the list is sorted by begin and the scan asks a few thousand times.
        lo, hi = 0, len(extents) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            b, e = extents[mid]
            if addr < b:
                hi = mid - 1
            elif addr >= e:
                lo = mid + 1
            else:
                return True
        return False

    sections = pe_sections(image)
    if not sections:
        print("# scan: no PE sections; no entries added", file=sys.stderr)
        return 0

    # Every code-range pointer in the image, by the virtual address of the word that holds it.
    pointers = []
    for name, vaddr, size, raw in sections:
        if name in (b".pdata", b".text"):
            continue
        end = min(len(image), raw + size)
        for off in range(raw, end - 3, 4):
            word = struct.unpack(">I", image[off:off + 4])[0]
            if CODE_LO <= word < CODE_HI and (word & 3) == 0:
                pointers.append((0x82000000 + vaddr + (off - raw), word))
    print("# scan: %d code pointers outside .text" % len(pointers), file=sys.stderr)
    pointers.sort()

    print("# scan: sections: " + ", ".join("%s@0x%08X %d bytes" % (n.decode(errors="replace"), 0x82000000 + v, sz)
                                          for n, v, sz, _ in sections), file=sys.stderr)

    runs = []
    current = []
    for addr, target in pointers:
        if current and addr == current[-1][0] + 4:
            current.append((addr, target))
        else:
            if len(current) >= RUN_MIN:
                runs.append(current)
            current = [(addr, target)]
    if len(current) >= RUN_MIN:
        runs.append(current)

    # A jump table is local: its entries are addresses inside one function, so they sit within a small window. A
    # vtable's entries are methods scattered across the whole image. Dropping the local runs is what separates the
    # two without needing exact function extents.
    spread = [r for r in runs if max(t for _, t in r) - min(t for _, t in r) >= 0x10000]
    print("# scan: %d runs survive the locality test (entries spread over 64 KB or more)" % len(spread),
          file=sys.stderr)

    seen = set()
    entries = []
    for run in spread:
        for addr, target in run:
            if target in starts or target in seen or covered(target):
                continue
            seen.add(target)
            entries.append((target, run[0][0], len(run)))
    entries.sort()

    print("# scan: %d code-pointer runs of %d or more, %d distinct targets not described by .pdata" %
          (len(runs), RUN_MIN, len(entries)), file=sys.stderr)
    print("")
    print("# Added by tools/scan_vtable_targets.py: targets the guest calls through tables in the image that .pdata")
    print("# does not describe, so the codegen never emitted them and the call landed in the miss resolver.")
    for target, run_start, run_len in entries[:MAX_ENTRIES]:
        print("# 0x%08X, found in the run at 0x%08X (%d pointers)" % (target, run_start, run_len))
        print('[entrypoint.functions."0x%08X"]' % target)
    if len(entries) > MAX_ENTRIES:
        print("# ... %d more candidates not added in this pass" % (len(entries) - MAX_ENTRIES), file=sys.stderr)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:  # never fail the codegen pass over a scan
        print("# scan failed: %r; no entries added" % (exc,), file=sys.stderr)
        sys.exit(0)
