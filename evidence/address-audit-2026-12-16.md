# The address audit: every guest function the port calls or hooks, checked against the image

2026-12-16. This is the record of a fault class that cost this port months of
"it dies at startup and nothing in the log says why", what it turned out to be,
what was repaired, what was deliberately left alone, and how to redo the check
in a few seconds.

## The fault

The port calls and hooks guest code by address: `REX_EXTERN(__imp__sub_XXXXXXXX)`
to call a guest function, `REX_FUNC(sub_XXXXXXXX)` / `TW2DE_RENUT_DEVICE_HOOK` to
hook one. Those addresses came from the Switch port's N&B symbol map. **In this
image the N&B address of a D3D function is exactly 0x1080 past the real entry.**
So a call to `sub_82D2C598` did not call `D3DDevice_Resolve`; it jumped 0x510
bytes into `sub_82D2C088` with a stack frame and registers that function's own
prologue never set up. The guest's divide-by-zero guard (`twi 6,r11,0`) then
trapped, the trap handler logged it, and the process died milliseconds after the
first clear.

The same fault, in the same shape, was in the shader hooks: `sub_82D091B8` and
`sub_82D08828` are inside other functions and have no callers at all, so the two
shader hooks never fired once in any build.

## What was repaired

Each repair is "move the call and the hook to the address the image and the
generated tree agree is a function start". Nothing else changed.

| what | was (N&B) | now | evidence for the new address |
| --- | --- | --- | --- |
| D3DDevice_ClearF | 0x82D18CB8 | 0x82D17C38 | .pdata start, 3 bl callers; old address is a `beq` inside another function |
| D3DDevice_Resolve | 0x82D2C598 | 0x82D2B518 | .pdata start, 12 bl callers; old address is `stw r7,0x88(r1)`, 0x518 into sub_82D2C080 |
| D3DDevice_BeginTiling | 0x82D22DD8 | 0x82D21D58 | .pdata start, 1 bl caller |
| D3DDevice_EndTiling | 0x82D23148 | 0x82D220C8 | .pdata start, 1 bl caller |
| D3DResource_Destroy | 0x82D0D8C8 | 0x82D0C848 | .pdata start, 1 bl caller |
| XGRegisterVertexShader | 0x82D091B8 | 0x82D08138 | .pdata start, 2 bl callers, prologue, zeroes a 0x368-byte object, stores the physical part at +0x20, writes type word 6 at +0 |
| XGRegisterPixelShader | 0x82D08828 | 0x82D077A8 | 2 bl callers, writes type word 7 at +0 |

The five D3D ones are commit 72ae374 (the build the phone tests). The two shader
ones are commit c7716fc, held: they turn on a path (guest shader setup plus the
port's host registration) that has never run in this port, so they ship with a
kill switch rather than as the default build.

## The tool

`tools/pdata_function_starts.py`. It reads the .pdata section of the unpacked
image (77,295 big-endian Xenon RUNTIME_FUNCTIONs at 0x29BA00) and classifies any
address:

```
python3 tools/pdata_function_starts.py image.bin --check 0x82D2C598 0x82D2B518
python3 tools/pdata_function_starts.py image.bin --from-file addrs.txt
python3 tools/pdata_function_starts.py image.bin --json starts.json
```

The verdicts are `START`, `ENTRY`, `LEAF?`, `ENTRY-LIKE` and `FRAGMENT`, and the
docstring explains why .pdata alone is not enough in either direction: it omits
functions the tree does compile (0x82D077A8, the pixel shader entry, is called
from two sites and .pdata counts it inside 0x82D071E8), and it spans code the
compiler outlined into separate entries (0x82D130C8 is called from three sites
yet .pdata counts it inside 0x82D12C50). That is why the tool also counts `bl`
targets and looks for a return just before the address.

`--check` exits 1 when it finds a `FRAGMENT`, so it can gate a script.

## The audit

Every guest address the port names - 106 of them, from every `REX_EXTERN` and
`REX_FUNC` in `src/`, `renut_engine/` and `renut_plume/` - was checked with the
tool. All of the addresses the port *calls* on the startup path are function
starts after tonight's repairs.

Six calls in the tw2de enhancement files are still fragments, and they are left
alone on purpose:

| file | address | where it lands |
| --- | --- | --- |
| `renut_engine/cpu/tw2de_language.cpp:90` | 0x82342230 | inside 0x823421D0, a copy loop body |
| `renut_engine/cpu/tw2de_camera_speed.cpp:154` | 0x8259DF08 | inside 0x8259DEB8 |
| `renut_engine/cpu/tw2de_skip_boot_prompts.cpp:95` | 0x826F9490 | inside 0x826F9438 |
| `renut_engine/cpu/tw2de_skip_boot_prompts.cpp:92` | 0x826FAC20 | +0x20 into 0x826FAC00, which is an epilogue (`bl`, `addi r1,r1,0x60`, `mtlr`, `blr`) |
| `renut_engine/cpu/tw2de_skip_boot_prompts.cpp:94` | 0x826FC110 | inside 0x826FC008 |
| `renut_engine/cpu/tw2de_usm_ffmpeg.cpp:467` | 0x828BB068 | inside 0x828BA8D8, a branch inside a loop |

Each of those is a Switch-port enhancement that deliberately runs "the rest of
the original" from a chosen point, not "the function from its entry". Re-pointing
them at the enclosing entry would change what they do in a way the image cannot
confirm, and none of them is on the startup path (boot-prompt skipping, a
language string assignment, a camera-speed tweak, the USM macroblock decoder).
A guess there would look like a fix and would not be one.

## Redoing the audit

1. Unpack `default.xex` to a PE image (the retail AES key and the block table are
   in `tools/recomp_xex.py`; the result is 26,542,080 bytes, base 0x82000000).
2. Collect the addresses the port names:
   ```
   rg -oN 'REX_(EXTERN|FUNC)\(__?imp__?sub_([0-9A-Fa-f]{8})' -r '$2' src/ renut_engine/ renut_plume/ \
     | sed 's/.*://' | sort -u > addrs.txt
   ```
3. `python3 tools/pdata_function_starts.py image.bin --from-file addrs.txt`

Anything printed as `FRAGMENT` is a call that does not do what the port thinks it
does. Fix it by finding the function that contains it (the tool prints the start)
and checking that the new address is a `START` or an `ENTRY`, or leave it alone
and say why.
