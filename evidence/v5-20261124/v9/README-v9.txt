v9 (2026-11-25): on-phone generic tail-method lowering. No game code in these files.
tw2_tail.inc: generic interpreter source embedded in LocalRepairEngine (TAIL_RUNTIME); reads guest instruction words from loaded guest memory at run time, validates the range before executing, rejects unsupported patterns with REX_FATAL.
mk8.py: assembles the 138-function repair source with tw2t_run wrappers (addresses only). vec_v8.out: host differential vs independent Python PPC model (400 vectors; 4 tail methods + 828BEEF0 + 833C0D68 clean). shim_v8.cpp feeds code words from a local image copy (not in repo).
arm-run-output-v9.txt: qemu ARM64 compile/link/harness with the shipped toolchain, count=138.
Mutation checks: swapped outside target caught (4 methods mismatched); wrong fallthrough and flipped-branch mutants hang the model (non-terminating, detected only as timeout, not by comparison).
Limits: scripted model + qemu, not the phone. 82B58CE0 not handled (its branch targets 82B58D28/82B58D50 are mid-function, unregistered).
