#include <cassert>
#include <random>
#include <set>
#include <cstdio>
#include "gap_coverage.h"
using namespace rex::codegen;
int main(){std::mt19937 rng(420);
for(int trial=0;trial<5000;trial++){
 std::vector<GapCoverageRange> ranges;std::vector<uint32_t> points;
 for(uint32_t owner=4;owner<400;owner+=4){bool gap=rng()%2;if(gap)points.push_back(owner);
  for(int j=0;j<3;j++){uint32_t start=owner+4*(rng()%20);ranges.push_back({start,uint32_t(start+4*(1+rng()%30)),owner,gap});}}
 std::vector<uint32_t> expect;
 for(auto point:points){for(auto r:ranges)if(r.start<=point&&point<r.end&&(!r.gap||r.owner<point)){expect.push_back(point);break;}}
 assert(FindAbsorbedGaps(ranges,points)==expect);
}puts("PASS: 5000 randomized coverage cases match brute-force cleanup");}
