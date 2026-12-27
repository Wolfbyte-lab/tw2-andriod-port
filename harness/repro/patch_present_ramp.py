#!/usr/bin/env python3
"""Insert the gamma-ramp lookup into present_ps.spirv.h (build 613).

Why hand-edited SPIR-V: the Vulkan present blob was compiled from HLSL that
is not in the tree (see the header comment in present_ps.spirv.h), and the
deko3d GLSL present_ps does have the ramp lookup while this blob does not:
UtilityPush.param1 (the ramp texture slot, as raw bits; 0 = no ramp) was
pushed by present.cpp and never read for a table lookup, so
tw2-srgb-output.txt / tw2-game-gamma.txt changed nothing on Vulkan.

This script makes the smallest possible edit, preserving everything else
byte for byte in meaning: in the entry-point wrapper, between the call that
produces the final colour (FXAA-or-bilinear + pow(param0), alpha = 1) and
the store to the output, it inserts

    slot = floatBitsToUint(param1)
    if (slot != 0) {
      ivec3 idx = ivec3(roundEven(clamp(rgb, 0, 1) * 255.0));
      rgb = vec3(texelFetch(ramp, ivec2(idx.r, 0), 0).r,
                 texelFetch(ramp, ivec2(idx.g, 0), 0).g,
                 texelFetch(ramp, ivec2(idx.b, 0), 0).b);
    }  // alpha untouched

exactly as renut_engine/gpu/shaders/deko3d/present_ps.glsl does it.
param1 == 0 (the default: neither flag, or an all-zero ramp the host
refuses to apply) branches straight to the original store, so the default
picture is identity by construction.

Usage: patch_present_ramp.py [present_ps.spirv.h]   (in place)
Refuses to run twice, and asserts the module shape it relies on, so a
regenerated blob fails loudly here instead of being patched blind.
Regenerate from HLSL/GLSL instead when a compiler + source are available;
then delete this script.
"""
import re
import struct
import sys

# SPIR-V opcodes used (verified against this module: OpExtInst Pow=26,
# FClamp=43 in its GLSL.std.450 set, so RoundEven=2; Lod operand bit=2,
# as its OpImageSampleExplicitLod already uses).
OP_EXT_INST = 12
OP_TYPE_VECTOR = 23
OP_CONSTANT = 43
OP_CONSTANT_COMPOSITE = 44
OP_FUNCTION = 54
OP_LOAD = 61
OP_STORE = 62
OP_ACCESS_CHAIN = 65
OP_VECTOR_SHUFFLE = 79
OP_COMPOSITE_CONSTRUCT = 80
OP_COMPOSITE_EXTRACT = 81
OP_IMAGE_FETCH = 95
OP_CONVERT_F_TO_S = 110
OP_BITCAST = 124
OP_F_MUL = 133
OP_I_NOT_EQUAL = 171
OP_PHI = 245
OP_SELECTION_MERGE = 247
OP_LABEL = 248
OP_BRANCH = 249
OP_BRANCH_CONDITIONAL = 250
GLSL_ROUND_EVEN = 2
GLSL_F_CLAMP = 43
IMAGE_OPERAND_LOD = 0x2

HEADER = """// Compiled host shader: present_ps -> SPIR-V, glslang HLSL front end, from reNut shaders/host/present_ps.hlsl,
// with the gamma-ramp lookup inserted by harness/repro/patch_present_ramp.py (build 613): the HLSL blob never
// read UtilityPush.param1, so the sRGB/game-gamma ramp present.cpp uploads never reached the screen on Vulkan
// (the deko3d GLSL present_ps has the lookup; this now matches it). param1 = ramp slot as raw bits, 0 = no
// ramp = the original picture, branch-skipped. The FXAA gate inside (param1 > 12) is untouched and stays
// unreachable under the host contract (slot bits are a denormal, or 0).
// tw2de (2026-12-21): patched so g_Push is a push constant block. The block was compiled as a uniform buffer at
// set 2 binding 0 (the D3D12 root-constant form), and on Vulkan nothing ever writes a uniform buffer there: the
// utility layout declares push constants at offset 0 and no buffer at set 2, so the shader read the texture
// table's slot as its constants. resolve_copy and stream_convert were compiled with the push constant form; this
// is the same edit applied to the compiled module: storage class Uniform -> PushConstant for the block and its
// member pointers, and the two binding decorations dropped. Regenerate from source when the HLSL is available.
// tw2de (2026-12-21): the texture arrays are declared with 8192 entries and the sampler arrays with 256,
// the counts the descriptor sets
// actually have (kTextureDescriptorCount). glslang emitted the HLSL unbounded arrays as one entry, and every
// index the shaders compute (a texture slot, a sampler slot) was out of bounds for that declaration: with
// robust buffer access on, which Android drivers default to, an out-of-range descriptor index reads as a null
// image and the sample is black. Regenerate from source when the HLSL is available.
#pragma once
#include <cstdint>
static const uint8_t g_present_ps_spirv[] = {
"""


def parse(path):
    src = open(path).read()
    body = src[src.index("{"):src.index("};")]
    data = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", body))
    assert len(data) % 4 == 0, "SPIR-V not word aligned"
    words = list(struct.unpack("<%dI" % (len(data) // 4), data))
    assert words[0] == 0x07230203, "bad SPIR-V magic"
    insts = []  # (word_index, opcode, operands)
    i = 5
    while i < len(words):
        wc, op = words[i] >> 16, words[i] & 0xFFFF
        assert wc >= 1 and i + wc <= len(words), "truncated instruction"
        insts.append((i, op, words[i + 1:i + wc]))
        i += wc
    return words, insts


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else \
        "renut_engine/host_shaders/present_ps.spirv.h"
    words, insts = parse(path)
    bound = words[3]
    ops = [op for _, op, _ in insts]
    assert OP_IMAGE_FETCH not in ops, "already has OpImageFetch: patched or regenerated, refusing"

    # Ids this edit relies on, each checked against the module's own shape:
    # types float=6 vec3=14 vec4=9 uint=36 int=44 bool=160 image=35,
    # g_Textures=40 (set 0 binding 0), g_Push=43 (push constant),
    # ptr-to-uniform-image=49, ptr-to-push-float=568, consts 0.0f=65,
    # 1.0f=237, 0u=114, member5 index 5 (int) =567, GLSL.std.450 set=1,
    # entry wrapper main=4, its first label=5, output var=636.
    def has(op, operands):
        return any(o == op and a == operands for _, o, a in insts)
    assert has(22, [6, 32]) and has(23, [14, 6, 3]) and has(23, [9, 6, 4])
    assert has(21, [36, 32, 0]) and has(21, [44, 32, 1]) and has(20, [160])
    assert has(25, [35, 6, 1, 0, 0, 0, 1, 0])          # OpTypeImage 2D sampled
    assert has(59, [39, 40, 0]) and has(71, [40, 34, 0]) and has(71, [40, 33, 0])
    assert has(59, [42, 43, 9])                          # g_Push, PushConstant
    assert has(32, [49, 0, 35]) and has(32, [568, 9, 6])
    assert has(43, [6, 65, 0]) and has(43, [6, 237, 0x3F800000])
    assert has(43, [36, 114, 0]) and has(43, [44, 567, 5])
    assert has(11, [1, 0x4C534C47, 0x6474732E, 0x3035342E, 0])  # GLSL.std.450

    # The entry wrapper: OpFunction main(4), ..., call -> 639, store 636,639.
    fn = next(i for i, op, a in insts if op == OP_FUNCTION and a[1] == 4)
    store = next(i for i, op, a in insts if i > fn and op == OP_STORE and a[0] == 636)
    colour = next(a[1] for i, op, a in insts if i == store)
    call = [a for i, op, a in insts if fn < i < store and op == 57]
    assert call and call[-1][1] == colour, "final colour is not the wrapper call result"
    entry_label = next(a[0] for i, op, a in insts if fn < i < store and op == OP_LABEL)
    first_fn = next(i for i, op, a in insts if op == OP_FUNCTION)

    nxt = bound
    def new_id():
        nonlocal nxt
        nxt += 1
        return nxt - 1

    ivec2, ivec3 = new_id(), new_id()
    c255f, c255v, c0v, c1v, c0i = new_id(), new_id(), new_id(), new_id(), new_id()
    decls = [
        (OP_TYPE_VECTOR, [ivec2, 44, 2]),
        (OP_TYPE_VECTOR, [ivec3, 44, 3]),
        (OP_CONSTANT, [6, c255f, struct.unpack("<I", struct.pack("<f", 255.0))[0]]),
        (OP_CONSTANT_COMPOSITE, [14, c255v, c255f, c255f, c255f]),
        (OP_CONSTANT_COMPOSITE, [14, c0v, 65, 65, 65]),
        (OP_CONSTANT_COMPOSITE, [14, c1v, 237, 237, 237]),
        (OP_CONSTANT, [44, c0i, 0]),
    ]

    (ptr, p1f, slot, has_ramp, merge, ramp, rgb, clamped, scaled, rounded,
     idx3, tex_ptr, img, out, final) = [new_id() for _ in range(15)]
    idx = [new_id() for _ in range(3)]
    coord = [new_id() for _ in range(3)]
    texel = [new_id() for _ in range(3)]
    chan = [new_id() for _ in range(3)]
    alpha = new_id()

    code = [
        # slot = floatBitsToUint(g_Push.param1); if (slot == 0) skip to merge.
        (OP_ACCESS_CHAIN, [568, ptr, 43, 567]),
        (OP_LOAD, [6, p1f, ptr]),
        (OP_BITCAST, [36, slot, p1f]),
        (OP_I_NOT_EQUAL, [160, has_ramp, slot, 114]),
        (OP_SELECTION_MERGE, [merge, 0]),
        (OP_BRANCH_CONDITIONAL, [has_ramp, ramp, merge]),
        (OP_LABEL, [ramp]),
        (OP_VECTOR_SHUFFLE, [14, rgb, colour, colour, 0, 1, 2]),
        (OP_EXT_INST, [14, clamped, 1, GLSL_F_CLAMP, rgb, c0v, c1v]),
        (OP_F_MUL, [14, scaled, clamped, c255v]),
        (OP_EXT_INST, [14, rounded, 1, GLSL_ROUND_EVEN, scaled]),
        (OP_CONVERT_F_TO_S, [ivec3, idx3, rounded]),
        (OP_ACCESS_CHAIN, [49, tex_ptr, 40, slot]),
        (OP_LOAD, [35, img, tex_ptr]),
    ]
    for c in range(3):
        code += [
            (OP_COMPOSITE_EXTRACT, [44, idx[c], idx3, c]),
            (OP_COMPOSITE_CONSTRUCT, [ivec2, coord[c], idx[c], c0i]),
            (OP_IMAGE_FETCH, [9, texel[c], img, coord[c], IMAGE_OPERAND_LOD, c0i]),
            (OP_COMPOSITE_EXTRACT, [6, chan[c], texel[c], c]),
        ]
    code += [
        (OP_COMPOSITE_EXTRACT, [6, alpha, colour, 3]),
        (OP_COMPOSITE_CONSTRUCT, [9, out, chan[0], chan[1], chan[2], alpha]),
        (OP_BRANCH, [merge]),
        (OP_LABEL, [merge]),
        (OP_PHI, [9, final, out, ramp, colour, entry_label]),
        (OP_STORE, [636, final]),
    ]

    def encode(seq):
        out_words = []
        for op, operands in seq:
            out_words.append(((len(operands) + 1) << 16) | op)
            out_words += operands
        return out_words

    new_words = (words[:first_fn] + encode(decls) + words[first_fn:store]
                 + encode(code) + words[store + 3:])
    new_words[3] = nxt  # bound
    data = struct.pack("<%dI" % len(new_words), *new_words)
    with open(path, "w") as f:
        f.write(HEADER)
        for i in range(0, len(data), 16):
            f.write("  " + ",".join("0x%02x" % b for b in data[i:i + 16]) + ",\n")
        f.write("};\n")
    print("present_ps: %d -> %d bytes, bound %d -> %d, OpImageFetch x3, "
          "param1=0 identity branch" % (len(words) * 4, len(data), bound, nxt))


if __name__ == "__main__":
    main()
