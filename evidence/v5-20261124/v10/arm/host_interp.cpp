// host driver: uses shim memory; compiled with the host header
#include "tw2_probe_pch.h"
#include <cstdio>
#include <cstdlib>
#include <string>
extern "C" const char* glog();extern "C" void gmem_reset(uint64_t);extern "C" uint32_t gstub_mix(uint32_t,uint32_t);
extern "C" unsigned tw2_repair_count();extern "C" uint32_t tw2_repair_address(unsigned);extern "C" PPCFunc* tw2_repair_function(unsigned);
static void setw(uint32_t a,uint32_t v){gmem_store(a,4,v);}
static uint32_t getw(uint32_t a){return (uint32_t)gmem_load(a,4);}
static size_t logpos=0;
static uint32_t callfn(PPCFunc* f,PPCContext& c){f(c,nullptr);std::string l=glog();uint32_t t=0;size_t p=l.find('X',logpos);while(p!=std::string::npos){if(p==0||l[p-1]=='\n')t=(uint32_t)strtoul(l.c_str()+p+1,nullptr,16);p=l.find('X',p+1);}logpos=l.size();return t;}
#include "drv.inc"
int main(int argc,char**argv){int N=argc>1?atoi(argv[1]):64;gmem_reset(1);
 const uint32_t R[5]={0x82956D20,0x829A6E90,0x829C3F40,0x829C4058,0x82B58CE0};
 for(int r=0;r<5;r++){PPCFunc*f=nullptr;for(unsigned i=0;i<tw2_repair_count();i++)if(tw2_repair_address(i)==R[r])f=tw2_repair_function(i);
  for(uint32_t a=0;a<0x1000;a+=4)setw(a,0);runcases(f,R[r],N);}
 return 0;}
