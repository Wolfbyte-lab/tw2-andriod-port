// Experimental exact coverage index for absorbed GAP_FILL cleanup.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>
namespace rex::codegen {
struct GapCoverageRange { uint32_t start, end, owner; bool gap; };
inline std::vector<uint32_t> FindAbsorbedGaps(
    std::vector<GapCoverageRange> ranges, std::vector<uint32_t> points) {
  std::sort(ranges.begin(), ranges.end(), [](auto a, auto b){return a.start<b.start;});
  std::sort(points.begin(), points.end());
  uint32_t nongapEnd=0, gapEnd=0, secondEnd=0, gapOwner=0, secondOwner=0;
  size_t next=0;
  std::vector<uint32_t> removed;
  for (uint32_t point:points) {
    while(next<ranges.size() && ranges[next].start<=point) {
      auto r=ranges[next++];
      if(!r.gap) { nongapEnd=std::max(nongapEnd,r.end); continue; }
      if(r.owner==gapOwner) gapEnd=std::max(gapEnd,r.end);
      else if(r.owner==secondOwner) secondEnd=std::max(secondEnd,r.end);
      else if(r.end>secondEnd) {secondEnd=r.end;secondOwner=r.owner;}
      if(secondEnd>gapEnd) {std::swap(gapEnd,secondEnd);std::swap(gapOwner,secondOwner);}
    }
    const uint32_t otherEnd=gapOwner==point?secondEnd:gapEnd;
    if(nongapEnd>point || otherEnd>point) removed.push_back(point);
  }
  return removed;
}
}
