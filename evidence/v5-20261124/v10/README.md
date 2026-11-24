# v10 (generic tail interpreter extension), private evidence

- tw2_tail.inc: generic bounded interpreter, now also supports addis (lis form), in-range unconditional b, blr, and `or`. Reads guest words at run time; validates the whole range first; REX_FATAL on unsupported opcode/target. Contains no game code. Run-time interpretation, not ahead-of-time lowering.
- Added range 82B58CE0..82B58D58 (a routine whose tail blocks 82B58D18/82B58D44 are separately registered baseline functions; they stay registered, no hint on 82B58CE0).
- vec10.py/shim_v10.cpp: independent Python PPC model vs the generated library, 300 deterministic cases per function; lbzu (primary opcode 35) added to the model. Result: 139 clean, 0 mismatches.
- Mutation checks on the new range (blr to fallthrough, addis shift, b target +4): all detected (mismatch 300/300, 243/300, 134/300 cases).
- mut3.out/mut4.out: earlier mutation runs. mut3 used a zero-filled memory shim, which hid rlwinm mutants; mut4 uses biased memory and catches them.
- mvn10.log: Maven 29 tests pass with SET_ID tw2-repair-set-v10-139.
- Not run: ARM64/qemu and phone execution of the v10 range. Host model only.
