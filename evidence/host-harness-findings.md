# Host harness: what it took to run the guest, and where it stops

Branch `ci/rexglue-sdk-pinned`. Written after the session of Dec 12-13, 2026. The Android
build and `main` are untouched by everything here.

## Result

The recompiled guest runs on a Linux x86-64 host: `Runtime::Setup` succeeds, the XEX loads,
the module launches, the guest thread stays running with its own kernel threads, the
probes fire, the guest calls the kernel, and it faults inside its own recompiled code with a
named function, source line, register set and mapping.

It does not reach a draw. It stops when the guest reads a pointer the kernel never gave it.

## The three bugs that made the harness lie

**1. The tolerant link turned every missing function into the load base.**
`-Wl,--unresolved-symbols=ignore-all` was needed because the guest references functions
with no recompiled body. In a PIE the address of an undefined symbol is the load base plus
zero, so the guest's function-address table held slots pointing at offset 0 of the binary
and the launcher jumped there. The fault was page-aligned, at `rip == addr == base`, which
reads like a null call but is not one.

**2. g++ does not emit the weak alias rexglue relies on.**
rexglue emits each guest function once, as `__imp__sub_XXXXXXXX`, with the plain name
`sub_XXXXXXXX` as a weak alias. clang emits both; g++ emits only the `__imp__` name. The
guest's table asks for the plain name, so 119,731 functions were "undefined" while their
bodies were in the same archive. `tools/gen_guest_stubs.py` reads the linker's own
undefined-reference list (the link uses `-Wl,--no-demangle` so the names are usable) and
emits a tail jump per plain name:

```
        .globl  sub_82340000
        .type   sub_82340000, @function
sub_82340000:
        jmp     __imp__sub_82340000
        .size   sub_82340000, .-sub_82340000
```

` .globl NAME` followed by `.set NAME, OTHER` does **not** define `NAME` when `OTHER` is
external: GAS drops it and the object contains no `NAME`. Verified in ten seconds locally,
after a run where the generated file compiled and did nothing.

**3. The harness ran a different program from the phone.**
`build.yml` applies three patches to `generated_src` (import overrides, call-site probes,
the indirect-call guard) and compiles the runtime sources behind them. The harness applied
none of them. It now applies all three, in the same order, and compiles
`tw2_indirect_guard.cpp`, `tw2_uncompiled_call.cpp`, `tw2_guest_function_starts.cpp` and
`tw2_import_overrides.cpp` into itself. Nothing in the port changed for the harness.
`tw2_guest_pc.cpp` is left out: it reads the arm64 `mcontext_t`, and the harness samples
`lr` itself.

## How the build works now

Two passes, in `.github/workflows/host-harness.yml`:

1. configure and build with the tolerant link, to produce the object files;
2. run `tools/gen_guest_stubs.py` over the linker's undefined-reference list, writing
   `build/missing_stubs.S`; relink without the tolerant flag, repeating up to four rounds if
   the linker names more.

The guest is an **object** library, not a static one. A linker does not extract an archive
member to satisfy a weak reference, so as a static library the table's slots stayed
unresolved even though the bodies were in the archive.

## Diagnostics that exist now

- fault handler over the SDK's, using `write(2)` only: signal, `si_addr`, `rip`, the
  mapping the `rip` is in (read from `/proc/self/maps` in chunks), the first stack return
  addresses with their mappings, and the whole guest register set from the live
  `PPCContext`, in one write so two guest threads cannot interleave it
- the symbolizer step prints the function, the generated source line and its neighbours
- `HARNESS: binary base` so a fault address becomes a file offset

## Where the guest stops

Two crashes, both "the guest used an answer it did not get":

- **data files absent**: `game:\data\names.pool`, `staticshader.cache`,
  `compiledscripts.w2scripts` and the config inis all return not-found, then
  `lwz r31,20(r26)` in `sub_82F776D0` (recomp.111.cpp:27696) with `r26 = 0`
- **data files present but empty**: the opens succeed, and the guest dies in `sub_8286BEF0`
  called from `0x82F7BEB8`, at `lwz r5,8(r4)` with `r4 = 0xFFFFFFF8` (a null pointer minus
  eight), which lands on guest address zero

The last guest calls before the second crash are `XamApp`, `XamNotifyCreateListener`, and
two `__imp__NetDll_getsockname STUB` lines. The SDK answers the socket query with its stub;
the port has no network override. A stub that reports success without filling its
out-parameter leaves the guest holding a null. That is a candidate, not established: the
phone logs do not show the call, and the digests are condensed, so their silence is not
proof either way.

## The finding that matters for the phone

An import stub that reports success without filling its outputs is worse than one that
fails. `NetDll_getsockname` is answered by the linked archive's stub, which returns success
and leaves the caller's name buffer untouched; the guest then loads through whatever was in
it. On the harness that was a null pointer minus eight, and the fault named the instruction.

`src/tw2_import_overrides.cpp` now answers that call with `WSAENOTSOCK` instead of a false
success, behind `TW2_HONEST_STUB_FAILURE` so the old behaviour is one flag away. The rule
generalises: any other import whose stub reports success without writing its outputs should
get the same treatment, one import at a time, because a caller is written to handle a failed
query and almost never a success with garbage.

## Two capabilities the harness gained at the end

**Import interposition.** A definition in the executable wins over the shared SDK's symbol,
so the harness can answer or observe any import without touching the port. Proven with
`harness/tw2_import_interpose.cpp`, whose line appeared for both calls of an import the SDK
otherwise stubs. That is the cheap alternative to building the SDK statically: it answers
"can the harness test import behaviour" with yes, for the price of one small file.

**A full request list.** The SDK logs only failed opens, so the moment a file exists the
request disappears from the log. Running the harness under `strace -e trace=openat,open,
stat,newfstatat,access` records every path the guest asks for, in order, with the result,
which turns "how much data does it need" into a count.

## Open decisions

- implement the network imports properly (port change, needs the socket layer) or leave the
  port alone and keep the harness as the instrument it now is
- extending the uncompiled-call interpreter to cover `0xFBA1FFE0` was approved, but no run
  on the current path reaches the interpreter, so it fixes a crash we no longer see
- stage two (renut + lavapipe on the runner) is still not authorized

## The register dump was not the faulting thread's

With both of the game's data files in place the fault did not move: `sub_82F776D0`, guest
address `0x14`, a `lwz` of offset `20` from a null base. Reading it as "the guest called that
function with a null object" was wrong, and two facts say so:

- the function copies its first argument into the register the load uses and touches that
  argument twelve bytes earlier, so a null argument would have faulted there first
- the stack pointer in the dump belongs to a different function's frame: the call it sits in
  passed `r1+80` as the out-pointer, and the dump's `r5` is exactly that address

What is true: the harness published the launching thread's `PPCContext` once, and the game
starts its own guest threads. A fault on one of those prints another thread's registers. The
fault *instruction* is still trustworthy, because it comes from the kernel and the debug info,
not from the guest context. So the register dump needs a thread label, and the call chain has
to come from the host stack, where each recompiled guest function is a real frame.

`tools/ci/symbolize_fault.py` now does that: it resolves every return address in the harness
binary on the faulting thread to a generated source line, names the guest function enclosing
that line, prints the guest return address stored there, and prints the call sites of the
function that faulted, which is where the null argument is made. The harness now labels the
dump with the faulting thread id and the launching thread id, and walks 96 stack words instead
of 12, because a generated frame is 160 bytes and 12 words never reach the next one.
