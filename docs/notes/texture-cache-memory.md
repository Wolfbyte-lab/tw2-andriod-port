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
