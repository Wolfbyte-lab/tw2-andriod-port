# Initial registration performance experiment

`initial-registration-performance.patch` applies to the pinned himdo SDK
cc5f03dd0488720a0f277412d7c36b63964d5b18. It is not applied to the diagnostic
libraries or production codegen tool, and is not a claim that codegen completes.

Source inspection found that each addFunction scans all previous functions via
notifyFunctionAdded. Register creates imports, helpers and about 77k PDATA
functions, but no unresolved jumps. The legacy isPending alias includes newly
registered functions. This produces quadratic scans that can do no useful work
during this initial phase.

The patch scopes notification suppression to Register on an empty graph only.
Reused graphs preserve the original path. An RAII guard restores notification on
success, returned errors and exceptions. Normal discovery remains unchanged.

Validation so far: git apply --check succeeds. Both modified implementation
files pass ARM64 Android API31 clang++ syntax checks using the pinned SDK build
includes. A focused host test extracts the exact patched SDK graph methods and uses SDK
headers. It registers 77,295 nodes in 0.042 seconds and confirms reactive
resolution still works after registration ends. It refuses optimization on a
nonempty graph. This is an isolated algorithm test, not an end-to-end benchmark.
The test has a GCC11-only byteswap compatibility shim; production SDK files are
not changed by that shim.

Run with the patch temporarily applied:
`python3 tools/sdk-patches/run_registration_test.py /path/to/sdk`

No end-to-end speedup or generated output has been verified. Before
using this patch for production, build a host codegen tool and test initial
registration, re-registration with unresolved jumps, normal reactive resolution,
and error exit. Do not substitute an unverified executable hash or copy maps
from a different game build.

## Target-index notification experiment

`target-index-notifications.patch` applies after the initial-registration patch.
It indexes unresolved jump owners by target address, avoiding scans of every
function whenever a new target appears. It retains tryResolveAgainst semantics,
including existing treatment of calls. Removed/replaced owner addresses are
looked up again before use; stale entries do not retain pointers. It does not
change GAP_FILL cleanup or trust unknown game maps. This is experimental.

## Exact-input phase results, 24 November 2026

A host codegen tool built from the pinned SDK with these local patches reached
Register0.60s, Discover0.71s, GapFill4.17s, Merge5.81s and Validate5.89s. Earlier
released-tool probes timed out in Register. These are not a controlled compiler
benchmark and are not gameplay evidence.

The original absorbed-gap cleanup was confirmed as the GapFill bottleneck by
substep instrumentation. gap-cleanup-index.patch replaces it with a sweep using
two greatest active gap extents with distinct owners and the greatest nongap
extent. It preserves block holes and CONFIG/PDATA declared range behavior.
5,000 randomized coverage cases match the original brute-force removal rule.
Run test_gap_coverage.cpp as a standalone C++20 host test.

Fourteen direct-branch target hints were independently decoded from the owner's
exact input. owner-branch-hints.json records only their addresses and exact
input digest. No binary bytes are included. With these hints, analysis passes and
emission starts around6.37s. No force/ignore-error option is used.

ldbrx-builder.patch adds the missing 64-bit byte-reverse load using the existing
lwbrx pattern, retaining RA=0 semantics and the MMIO path. emitter-active-owner.patch
uses the active emitting function for internal conditional branch ownership when
the nearest-base graph lookup picks an overlapping nested function. Known
external function entry points still take precedence. These changes compile but
need instruction/emitted-code tests before production use.

Emission has not completed. A bounded run was killed with exit137 around35s
after tens of thousands of functions; memory pressure is suspected, not proved.
The writer retains all bodies and reference sets until every function is emitted.
Next step is bounded-memory staging with final byte-equivalence checks on small
fixtures. Do not rerun the same failed large emission unchanged. No generated
game program, Android game build or gameplay success exists at this checkpoint.

## Later emission checkpoint

The active-owner patch did not fix the conditional target. It is retained only
as a discarded experiment, do not apply it. A fifteenth exact-image target at
0x82956d34 is reached by four independently decoded conditional branches. Adding
that entry removes those emission warnings. It is in owner-branch-hints.json.

Disk-staged-writer.patch stages emitted function bodies in a temporary file and
pending outputs in temporary files. It was compared against the original writer
on a four-function synthetic fixture: all nine outputs were byte-identical, and
second writes reported unchanged. Original-writer fixture was compiled under a
distinct BaselineCodegenWriter class name to avoid an ODR/layout conflict with
other codegen objects. No full-size output-equivalence proof exists yet.

release-analysis-before-emission.patch frees decoded analysis instructions after
validation, clearing function references before releasing storage. Emission uses
raw binary re-decoding. Large emission still receives SIGKILL near1.3GiB peak
RSS after more than110k emitted functions. Cause is consistent with memory
pressure but the host did not return an OOM reason. No completed output or runtime
success follows. Do not present these patches as a finished game port.

Next checks: inspect memory retention/allocator trimming on host only, reduce
reference-set retention if necessary, validate error paths and ldbrx emission on
synthetic fixture. Keep 0.3 native libraries unchanged until a new device-worthy
milestone is available.

## Completed generation, 24 November 2026

Later evidence supersedes the preceding resource blocker. Copying the reused
reference unordered_set preserves a large peak bucket capacity in every copy,
even when it currently has only a few elements. Moving each reference set and
resetting the source prevents that amplification. This fix is included in the
disk-staged writer patch. Exact-input run completed exit0 in21.17 seconds with
peak RSS490,896KiB,545 files written and271 C++ files. No generated game source
is committed. The private local output totals301,007,229 bytes.

All generated C++ files were scanned: zero REX_UNIMPLEMENTED calls, unresolved
call/branch traps, error markers or empty-function stubs. Android ARM64 API31
compiled init.cpp and representative recomp files0 and100. register.cpp exceeded
a30s bounded compile; full compilation/linking remains undone. Existing SDK
fpscr assembly-width warning remains. This is not proof of game execution,
semantic correctness, GPU success or a runnable game APK.

Current experimental patch application order after pinned Android SDK setup:
1. initial-registration-performance.patch
2. target-index-notifications.patch
3. gap-cleanup-index.patch
4. ldbrx-builder.patch
5. disk-staged-writer.patch
6. release-analysis-before-emission.patch
Do NOT apply emitter-active-owner.patch; its hypothesis was not the fix.
The fifteenth exact-input hint, not that patch, removed conditional warnings.

Temporary host malloc_trim instrumentation was used to diagnose memory and is
not part of these portable patches. Completion should be reproduced without
host instrumentation before treating the tool build as a release. All patches
remain experiments until broader fixture and runtime validation.
