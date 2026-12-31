// work1010d: guest page write-watch shadow census (held, opt-in).
//
// The production content checks (CheckedHash for textures, ExactHash for
// cached streams/indices) still decide everything. This census only arms
// the hashed guest pages read-only across every host view of physical
// memory, records first-write faults, and compares the watch verdict
// against the hash verdict at the next check of the same range:
//   hash changed + watch clean  = a write the watch missed (alias view,
//                                  DMA/kernel copy, host raw-view writer)
//   hash same    + watch dirty  = false dirty (false sharing on the page,
//                                  same-bytes rewrite, probe-invisible fill)
// It prices faults/frame and mprotect cost without ever trusting the
// watch, so a missed write cannot stale a texture or a stream copy.
// Off unless tw2-writewatch-census.txt is present at launch (restart to
// toggle, like every flag here); off is one latched byte check per hash.
#pragma once

#include <cstddef>
#include <cstdint>

namespace tw2ww {

struct Range {
  uint32_t phys;  // guest physical address of the first byte
  uint32_t size;  // bytes
};

// Kinds, for the census log split.
enum Kind : uint32_t { kStream = 0, kTexture = 1 };

// Call immediately before hashing 'ranges' (physical addresses), and
// After() with the hash that was taken. Before re-arms the pages before
// the hash reads them, so a write after the re-arm faults and a write
// before it is inside the bytes hashed: the only unobserved window is a
// write torn across the hash itself, which the fault still marks dirty.
// Returns a token for After(), or -1 when the census is off or the range
// is not censusable (not physical, map full, host page size not 4 KiB).
int BeforeRanges(const Range *ranges, int count, uint32_t kind, uint32_t mode);
// Same, for a host pointer into guest memory (raw physical view or one of
// the virtual views), as the cached-stream checks hold it.
int BeforePtr(const void *data, size_t bytes, uint32_t kind);
void After(int token, uint64_t hash);

}  // namespace tw2ww
