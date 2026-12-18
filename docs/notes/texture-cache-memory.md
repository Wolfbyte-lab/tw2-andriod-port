# texture.cache and the 2.5 GB (2026-12-17, evening)

State: open. No build tonight; the next build is the fix named at the bottom.

## What the runs show

RSS from the 18:2x run (build bb066a3), the last one before this note:

    250 MB -> 324 -> 401 -> 830 -> 2155 -> 3141 MB, then the process is killed

The steps are about 400 MB, 1.3 GB and 1 GB. The run dies at roughly t=14 s. There is no crash block, no
std::terminate, no signal: the system kills it (rss is what the low-memory killer looks at).

The last file the guest opens before the growth is `game:\data\texture.cache`, whose length the port now stats as
**773,702,956 bytes (738 MB)**. It is opened through the stream builder `sub_82F89570`, whose caller is
`sub_82344430+0xB0` (the guest PC trace right after the open names it), and that function calls `sub_823444F4`.

## What is ruled out

- **Not the physical allocator.** The kernel's own lines (`MmAllocatePhysicalMemoryEx`) total 16 allocations and 417 MB
  in the earlier run, and are absent in the later ones. The texture set is not what eats the memory.
- **Not our Size chain returning zero, any more.** `Tw2SliceSize` (0x82F71680) -> `Tw2InnerSize` (0x82472828) read the
  length at file object + 44. It used to be zero; build bb066a3 records the open's length per thread and answers from
  it. The run shows the length recorded ("last open this thread 773702956") and **no** "answered ... from the last open"
  line at all - the guest never asks our Size for that stream. The size path is correct and is not the lever.
- **Not a read we can see.** There is not one read line in the log. rex's kernel prints only reads it considers slow, so
  the 738 MB is read in chunks it does not report. The port has no hook on the read path.
- **Not a bad write.** The open used to write the length at `stream + 28 + 44`, which for staticshader.cache was
  0x003A005C (garbage) and for texture.cache was 0. bb066a3 removed that write; the remaining write (in Tw2InnerSize)
  only touches a guest heap address, 4-byte aligned, whose first word is a vtable in 0x82000000-0x84000000.

## Open questions for the next session

1. Where does the loader read `texture.cache` and how does it grow the buffer: realloc doubling, a fresh allocation per
   chunk, or a map? Walk up from `sub_82344430` to the loader and read the read wrapper it uses.
2. The open's flags are 0x21 for texture.cache and 0x20 for the ini files. Bit 0 is not understood. If it selects
   "map instead of copy", the loader's copy is the port's fault and the fix is smaller than touching the read loop.
3. The file object in the open line is 0x00000000 for texture.cache (and garbage for staticshader.cache), so the
   `+28` offset is not the file object for these streams. The object the guest's Size actually walks is 0x836F7DB0
   (from `inner Size at 0x82472828: object 0x43528CD0 inner 0x836F7DB0`), which is not reachable from the stream the open
   returns (0x43527E00). Worth understanding before anything else is written into a stream.

## Instruments already in the build (bb066a3)

- `TW2Probe: sub_82F89570 ... length N bytes, +44 ..., last open this thread N` - one line per open.
- `TW2Probe: alloc N MB from lr 0x........` - allocations of 16 MB or more through `sub_828B5218`, counted per call site.
  It has never fired: the texture path reaches its allocator through stored callbacks.
- `[sys] rss=N MB, JUMP +N MB since the last sample | last guest function <name>` - the two-second line plus a jump line.
- `Tw2InnerSize` answering from the last open, with the object guard.

## The loader, named (same evening, disassembly)

The guest PC traces after the texture.cache open name the code that runs during the growth:

    trace 37..45: lr sub_828D0E68+0x50  r3 = 0x027E1FFB, 0x04F172AF, 0x07434C7F, 0x095F5FFB, 0x0B3436C7,
                                          0x101A4AF7, 0x121670B7, 0x1419B28F, 0x1616CC1B

`sub_828D0E68` is a stream append:

    0x828D0E74  lwz r11, 0x2c(r5)   ; the buffer's write position
    0x828D0E7C  lwz r10, 0x10(r5)   ; its read position
    0x828D0E90  lwz r9,  0x0c(r5)   ; its base
    0x828D0EA4  lwz r9,  0x08(r5)   ; its size
    0x828D0EB4  bl memcpy           ; copy into base + (pos - read)
    0x828D0EC4  stw r8, 0x2c(r31)   ; advance the write position
    0x828D0ED0  ...                 ; no room: the grow path

r3 at each trace is the memcpy destination, walking upward through the buffer in the low (physical) range - 41 MB,
82 MB, 121 MB, ... - so the loader fills one large buffer, chunk after chunk.

Its caller is the stream's own Read method, at 0x824727FC..0x8247280C, in the same method block as the Size that the
port emulates:

    0x824727FC  bl RtlEnterCriticalSection (0x833BF0D4)
    0x82472808  lwz r5, 0x1c(r31)   ; the buffer object
    0x8247280C  bl sub_828D0E68     ; append
    0x82472814  bl RtlLeaveCriticalSection
    ...
    0x82472828  lwz r3, 0x1c(r3)    ; the Size the port answers (Tw2InnerSize)
    0x8247282C  b 0x828D0E20

So the object the port answers Size for (0x836F7DB0, from `inner Size at 0x82472828: object 0x43528CD0 inner
0x836F7DB0`) is exactly the buffer the loader appends into. The port's Size answer and the loader's buffer are the same
object - and the guest still reads to end of file, which means it is not asking for a size before it reads, or it is
reading a stream that is not this one.

Second caller of the append, 0x8249674C, sits in a different block (0x82496714 -> sub_828D0A70 -> sub_828D0E20 ->
0x82342128 -> append -> 0x828D0D90): a second reader with the same shape. Both need checking before the fix is chosen.

## The fix candidate, to be confirmed

If the loader copies the whole file because the file object it opened reports no size, the fix is the file object's
size (and/or the seek), not the append. Next: read `sub_824727E0`'s entry (the Read method) and the file object
0x836F7DB0's fields (+0x08, +0x0c, +0x10, +0x2c, +0x2c+...) at the moment of the open, and see whether a non-zero size
there makes the guest map or seek instead of reading to the end.

## The Size was reading the wrong field (2026-12-17, 19:40)

The guest's Size at 0x82472828 is two instructions, and the port's replacement did not mirror them:

    0x82472828  lwz r3, 0x1c(r3)   ; the object the stream wraps
    0x8247282C  b   0x828D0E20      ; 0x828D0E20: lwz r3, 0x18(r3); blr

The length is the wrapped object's word at **+0x18**. `Tw2InnerSize` read +44 (**0x2c**) instead, which the append at
0x828D0E68 uses as the write position and advances after every copy. So the guest asked for the size and was told zero
from a counter that had not moved yet, in every build that tried to fix this, and the loader kept reading to EOF and
growing its buffer.

It also explains why bb066a3's log line never appeared: that build only wrote and logged when the wrapped object's first
word looked like a vtable in 0x82000000-0x84000000, and the wrapped object's word 0 is a source pointer in the heap
(`sub_828D2968`: `lwz r10,0(r3); lwz r3,0(r10)`). The guard refused every time, so "the guest never asks our Size" was
inferred from a line that could not print. The guest does ask: the 17:2x log has
`stream inner Size at 0x82472828: object 0x43528CD0 inner 0x836F7DB0 -> size 0x00000000 (0)`.

Fix in this build: answer +0x18, drop the per-thread table, the write into the stream object and the vtable guard, and
log the answered value with both words so the digest says whether +0x18 is populated.

No mapping route exists, for the record. The guest's open (sub_82F89570) has three exits: the plain stream
(0x823446D8); with flags & 1 a 0x28-byte buffered wrapper (vtable 0x8225061C) that allocates a read buffer of the
caller's requested size at +0x10; with flags & 0x40 a second small wrapper. texture.cache opens 0x21, so it takes the
buffered one; the ini files open 0x20. None of them maps: there is no section or map call in the path, so nothing we
answer chooses copy over map. The port's own VFS is stdio only (src/tw2_vfs.cpp).

### Build 2ef188f (19:29 EET)

Green on the first try; APK 65,983,404 bytes, md5 e60a237b9bb825a63663040450c0601c, delivered at
https://gofile.io/d/M67MX1zj. Verified inside the delivered `lib/arm64-v8a/libwitcher2_port.so`: the new Size line is
there, the old "bytes from the last open" line is not, and the stamp says `commit 2ef188f`.

The line to read is `stream inner Size at 0x82472828: ... answered N bytes (+0x18 N, +0x2c M)`. N = 773702956 means the
guest now knows the size before it reads. N = 0 with M = 0 means the wrapped object never had a length, i.e. whatever
the guest queried to fill +0x18 answered zero, and the next read is that query (a kernel answer), not the stream.

### Where the memory is not

The buffered wrapper the flags&1 path builds (vtable 0x8225061C, 0x28 bytes) takes its buffer size from the open's
sixth argument, and the five `bl 0x82F89570` sites that pass flags 0x21 pass 0x1000 (4 KB), 0x40000 (256 KB) or a
global. So the wrapper's buffer is small; the 738 MB is the loader's own accumulation, not the stream's buffer. That is
why pre-sizing the stream was never the lever, and why the size the guest is told matters: it is what the loader would
allocate once instead of doubling.

## After the memory fix: the loading stall (2026-12-17, late)

The memory kill is gone (build 2ef188f: the stream Size read +0x2c, which is the append's write position, instead of
+0x18, which is the length the guest's own Size returns; fixed, RSS flat at 1179 MB, run alive at 130 s).

What is left: the guest stops submitting after 3 presents / 58 draws and never draws again.

- The spinner thread (tid 12990) runs the shared_ptr release at 0x829D4EF8, which decrements [obj+4] and, at zero,
  branches through [obj+0] slot 0. The target is 0, so the object has no vtable; the release returns E_FAIL
  (0x80004005) and the caller retries: 31,500 indirect misses, last lr 0x82A41058 (the return address of the
  `bl 0x829D4EF8` at 0x82A41054 inside the hash lookup sub_82A40FE0).
- The dispatch that produces it: 0x82F68550 reads a type byte from the stream cursor at [r4+0x18], multiplies by 4,
  indexes the handler table at 0x8374E470 (formed as `lis r9,0x8375; addi r29,r9,-0x1b90`), and bctrl's the entry.
- **All 256 slots of 0x8374E470 are zero in the image**: it is runtime state filled by a registration path, and the
  slot the loader asked for was never filled. Ten code sites reference it, all readers of the same shape
  (0x82E7A898, 0x82E7B4F8, 0x82F2B220, 0x82F2B3CC, 0x82F2B484, 0x82F2B7F4, 0x82F2C1C4, 0x82F2C414, 0x82F2C54C,
  0x82F2D28C); none of them stores to it, so the writer is still unfound.
- The pump line from build 5a179fc printed once with pred 0: the pump's loop condition is false, so that loop never
  ran in this build. The pump is not the spinner. The busy-wait-pump reading in the section above is wrong.
- The interpreter's lwarx/stwcx (src/tw2_uncompiled_call.cpp:651) are fake: plain load, and a store that always
  reports success, on the assumption of "one guest thread on this path" (this run has 57). Not tonight's cause - the
  interpreter ran 31,249 calls and stopped before the stall, and every function on the stall path is recompiled - but
  it is a real defect to fix.

Next read: who writes 0x8374E470. Look for a store to a computed address in that range (stwx), or a fill loop over a
static array of {id, handler} pairs; check whether the registering initialiser is a function the codegen never emitted
(the interpreter would then have run it, and the 31,249 interpreted calls happened early).

## 2026-12-18 01:30 — correction: the +0x37c chain, and the wrong conclusion it replaced

The 00:00-01:30 reading said "nothing filled the parent's +0x14, so the renderer's +0x37c was
never built". That is wrong. The user read the disassembly and found five errors in the first
annotated listing; this note records the corrected chain so the next run does not inherit it.

Corrected chain, each link read from the image:

- 0x828A43D8 `slwi r11,r30,0` is a copy of r30, not a shift. 0x828A43DC stores r30 at +0x37c.
  0x828A43E0 `cmpwi cr6,r11,0` and 0x828A43E4 `bne cr6,0x828A445C`: a non-null r30 skips ahead,
  a null r30 falls through into 0x828A43E8 and builds a new child from the video heap. So an
  empty +0x14 is not the failure - the code builds one.
- +0x37c is therefore null only if the 0x24-byte request at 0x828A4400 returned zero
  (0x828A4404 cmplwi r3,0 / 0x828A4408 beq 0x828A4444 -> r30 = 0 -> 0x828A4458 stores 0), or if
  something cleared the field afterwards.
- 0x828A4620 is `li r3,1`: the init returns success whether or not the allocation worked, so the
  failure is invisible until state 1 uses the pointer.
- +0x10 is a different block: 0x828A4294 loads it and 0x828A42A8 onwards calls two virtual methods
  on it and allocates 0x28 bytes. It never feeds +0x37c.
- The state machine ends at the blr at 0x828A3784. 0x828A3788 and 0x828A37B8 are separate leaf
  functions.
- Eight sites dereference +0x37c with no null test: 0x828A346C, 0x828A34C8, 0x828A35CC,
  0x828A35E8, 0x828A3690, 0x828A36B4, 0x828A3748, 0x828A33DC. A null check would hide the fault.

Why the wrong conclusion survived an hour: it rested on the absence of an indirect miss before the
first null call. An allocator that returns zero is an ordinary virtual call and leaves no miss
behind, so that argument could never see this failure.

The video heap's allocator is slot 0x28 of vtable 0x820FC170, at 0x829D6420. Commit 838d13a wraps
it to count requests and zero answers, which decides between the two remaining possibilities.

## 2026-12-18 03:05 — the run log proves the field was null, and the chain gains two ways

The 02:29 run (build d587193) settles one thing and adds two. In it both probes printed
"not a recompiled function; NOT wrapped", so every counter in that log is zero for want of an
install and proves nothing either way about the path.

- The null is real and it is the field. The one "unregistered 0x00000000" line in that log gives
  lr 0x828A33F4 and r3 0. The bctrl at 0x828A33F0 is the only call that can produce that lr, and
  r3 there is [this+0x37c] loaded at 0x828A33DC with nothing writing r3 in between. So +0x37c was
  zero at t=8s. A read of guest address 0 returns 0 in this port rather than faulting, which is
  why a null field turns into an indirect call to 0 and then 244 E_FAIL answers, instead of a crash.
- The register line printed with that miss is not this frame: r30 is the string pointer 0x83609080
  (0x828A33D0) at the bctrl, and the line says 1; r31 = 2 cannot be this either, because the state
  machine reaches the state-1 call only when [this+4] reads 1 and address 0 reads 0 here. Read the
  intercept's lr and r3, not the register line.
- The init's `this` is not the parent. Its only caller, 0x828995F8, passes r3 = the object
  0x828A5080 creates and r4 = its own object. So the +0x14 store at 0x828A4378 is the child's, and
  the parent's +0x14 is written by the setter at 0x82898C1C, which refuses a null argument.
- The child's constructor zeroes +0x37c at 0x828A5104. So the field is empty from construction, and
  there are four ways to reach state 1 with it empty: the 0x24-byte request answered zero; the
  parent's +0x14 was already zero when copied (setter never called, or refused); the init never ran
  on this object; or something cleared it after the init.
- 0x828A33B8 is the state-1 handler of the class built by 0x828A5080 (vtable 0x820EE7B8, slot 13 =
  the state machine 0x828A34F8) and nothing else calls it. The eight +0x37c reads split across two
  functions: three in 0x828A33B8 (0x828A33DC, 0x828A346C, 0x828A34C8) and five in the state machine
  (0x828A35CC, 0x828A35E8, 0x828A3690, 0x828A36B4, 0x828A3748).
- The object is not the movie player (0x690 bytes, vtable 0x820EEE30, built at 0x828ABC10, returned
  0x4341A000) and not the decoder (create 0x828B3B20). It is a third class, so the stall is a
  consumer on the movie path rather than the player's own creation.
- 0x82A61088, the small-allocation path a 0x24 request takes inside 0x829D6420, has its own zero
  return at 0x82A610DC: when the free list cannot satisfy the request and the pool will not grow
  (the flag at r1+0x50 stays clear after 0x82A60F18), it returns 0. No atomics needed.
- The guard in src/tw2_indirect_guard.cpp interprets any non-zero unregistered target, including
  0x433E80E8 (heap) and 0x7071AF90 (stack) from this run. A target outside the image cannot be code
  here, so those two executed whatever bytes were there. Worth narrowing later; not the stall.

Next read: run 19c58c6. Its report line prints the init's call count, how many times it left +0x37c
null, the last +0x37c value and the parent's +0x14. calls 0 means the init never ran; calls above 0
with parent +0x14 = 0 means the setter never filled it; parent +0x14 non-zero with +0x37c null means
the 0x24 request answered zero.
