#!/usr/bin/env python3
"""Embed a SPIR-V binary as a C++ header: embed_spirv.py <in.spv> <out.h> <symbol>"""
import sys

data = open(sys.argv[1], "rb").read()
symbol = sys.argv[3]
with open(sys.argv[2], "w") as f:
    f.write("#pragma once\n#include <cstdint>\n")
    f.write(f"static const uint8_t {symbol}[] = {{\n")
    for i in range(0, len(data), 16):
        f.write("  " + ",".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",\n")
    f.write("};\n")
