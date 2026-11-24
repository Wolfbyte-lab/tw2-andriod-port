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
