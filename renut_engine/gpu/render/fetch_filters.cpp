// tw2de (2026-10-31): see fetch_filters.h.
#include "fetch_filters.h"

#include <atomic>
#include <cstdio>
#include <cstring>

extern "C" void TW2_PortLog(const char *msg);

namespace renut::gpu {
namespace {

uint32_t Be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// Control flow opcodes that run a clause of ALU and fetch instructions (exec, cond exec, pred exec and their "end"
// forms): address (bits 0-11), count (12-14) and sequence (16-27, two bits an instruction, bit 0 = fetch) in the low
// word, the opcode in bits 12-15 of the high one.
bool IsExec(uint32_t opcode) { return (opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14; }

}  // namespace

FetchFilterOverrides ScanFetchFilters(const uint8_t *container) {
  FetchFilterOverrides out;
  if (!container)
    return out;
  const uint32_t flags = Be32(container);
  const uint32_t virtual_size = Be32(container + 4), physical_size = Be32(container + 8);
  const uint32_t shader_offset = Be32(container + 0x18);
  if ((flags & 0xFFFFFF00u) != 0x102A1100u || virtual_size > 0x10000 || physical_size > 0x100000 ||
      shader_offset + 8 > virtual_size)
    return out;
  const uint32_t physical_offset = Be32(container + shader_offset), code_size = Be32(container + shader_offset + 4);
  if (physical_offset > physical_size || code_size > physical_size - physical_offset)
    return out;
  const uint8_t *code = container + virtual_size + physical_offset;
  const uint32_t code_words = code_size / 4;

  // Round696 (checker/haze): the four filter fields are independent on
  // Xenos, and 3 (7 for anisotropy) means "use the fetch constant" for
  // that field only -- it is a deferral, not a value. The old scan
  // compared the whole packed value, so a constant fetched once with
  // mag=linear and once with mag=deferred (min/mip/aniso agreeing) was
  // marked conflicted and lost every override, leaving the fetch
  // constant's sampler for all its fetches: point where the shader
  // asked linear (squares on a magnified RT), or linear where it asked
  // point (blurred manual taps). Multi-tap post shaders (AO, bloom,
  // blur) are exactly the shape that mixes explicit and deferred
  // fields on one constant, and conflicts were never logged, so no
  // census could price it. Merge per field instead: a field keeps its
  // explicit value when every explicit fetch agrees, deferrals do not
  // vote, and only a field with two different explicit values is
  // dropped (the other fields still apply). Hardware-faithful; the
  // whole mechanism still turns off with tw2de_renut_fetch_filters.
  bool seen[32] = {};
  uint32_t raw_value[32] = {};   // first packed value (old conflict test)
  bool raw_differs[32] = {};     // a later fetch's packed value differed
  int32_t field_value[32][4] = {};  // explicit mag/min/mip/aniso, -1 = none
  uint32_t field_conflict[32] = {}; // bit per field with explicit disagreement
  for (auto &row : field_value)
    for (auto &v : row)
      v = -1;
  uint32_t fetched = 0;
  // The control flow comes first, a pair of 48-bit instructions in 3 words, up to the first clause's instructions.
  uint32_t cf_end = code_words;
  for (uint32_t w = 0; w + 3 <= cf_end; w += 3) {
    const uint32_t d0 = Be32(code + 4 * w), d1 = Be32(code + 4 * (w + 1)), d2 = Be32(code + 4 * (w + 2));
    const uint32_t lo[2] = {d0, (d1 >> 16) | (d2 << 16)};
    const uint32_t hi[2] = {d1 & 0xFFFF, d2 >> 16};
    for (int k = 0; k < 2; ++k) {
      const uint32_t opcode = (hi[k] >> 12) & 15;
      if (!IsExec(opcode))
        continue;
      const uint32_t address = lo[k] & 0xFFF, count = (lo[k] >> 12) & 7;
      uint32_t sequence = (lo[k] >> 16) & 0xFFF;
      if (address != 0 && address * 3 < cf_end)
        cf_end = address * 3;
      for (uint32_t i = 0; i < count; ++i, sequence >>= 2) {
        if (!(sequence & 1))
          continue;  // an ALU instruction
        const uint32_t at = (address + i) * 3;
        if (at + 3 > code_words)
          break;
        const uint32_t f0 = Be32(code + 4 * at), f1 = Be32(code + 4 * (at + 1));
        if ((f0 & 31) != 0)
          fetched |= 1u << ((f0 >> 20) & 31);  // TW2 (2026-11-14): every fetch that is not a vertex fetch
        if ((f0 & 31) != 1)
          continue;  // not a texture fetch (a vertex fetch, a LOD or gradient get or set)
        const uint32_t slot = (f0 >> 20) & 31;
        const uint32_t mag = (f1 >> 12) & 3, min = (f1 >> 14) & 3, mip = (f1 >> 16) & 3, aniso = (f1 >> 18) & 7;
        const uint32_t v = mag | min << 2 | mip << 4 | aniso << 6;
        if (!seen[slot]) {
          seen[slot] = true;
          raw_value[slot] = v;
        } else if (raw_value[slot] != v) {
          raw_differs[slot] = true;
        }
        const uint32_t fields[4] = {mag, min, mip, aniso};
        const uint32_t defer[4] = {3, 3, 3, 7};
        for (uint32_t f = 0; f < 4; ++f) {
          if (fields[f] == defer[f])
            continue;
          if (field_value[slot][f] < 0)
            field_value[slot][f] = int32_t(fields[f]);
          else if (field_value[slot][f] != int32_t(fields[f]))
            field_conflict[slot] |= 1u << f;
        }
      }
    }
  }
  uint32_t rescued = 0;    // old whole-value test conflicted, fields merge clean
  uint32_t conflicted = 0; // a field with two explicit values (that field dropped)
  for (uint32_t r = 0; r < 32; ++r) {
    if (!seen[r])
      continue;
    if (field_conflict[r]) {
      out.conflicts |= 1u << r;
      conflicted |= 1u << r;
    } else if (raw_differs[r]) {
      rescued |= 1u << r;
    }
    const uint32_t shifts[4] = {19, 21, 23, 25};
    const uint32_t masks[4] = {3, 3, 3, 7};
    uint32_t clear = 0, set = 0;
    for (uint32_t f = 0; f < 4; ++f) {
      if (field_value[r][f] < 0 || (field_conflict[r] >> f) & 1u)
        continue;
      clear |= masks[f] << shifts[f];
      set |= uint32_t(field_value[r][f]) << shifts[f];
    }
    if (clear) {
      out.slots |= 1u << r;
      out.clear[r] = clear;
      out.set[r] = set;
    }
  }
  if (rescued || conflicted) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "[fetch-filter-merge] rescued-slots %08X explicit-conflict-slots %08X "
                    "(per-field merge; conflicted field keeps fetch constant)",
                    rescued, conflicted);
      TW2_PortLog(line);
    }
  }
  out.fetched = fetched;
  return out;
}

void MergeFetchFilters(FetchFilterOverrides &into, const FetchFilterOverrides &from) {
  // Round696: merge per field, not per slot. The old whole-slot copy
  // dropped a vertex-shader field (say min) whenever the pixel shader
  // overrode any other field (say mag) of the same constant, although
  // the two never disagreed. Pixel fields still win where both give
  // one (one host sampler per slot; the pixel stage is the picture).
  for (uint32_t m = from.slots; m; m &= m - 1) {
    const uint32_t r = uint32_t(__builtin_ctz(m));
    into.slots |= 1u << r;
    into.set[r] = (into.set[r] & ~from.clear[r]) | (from.set[r] & from.clear[r]);
    into.clear[r] |= from.clear[r];
  }
  into.conflicts |= from.conflicts;
}

}  // namespace renut::gpu
