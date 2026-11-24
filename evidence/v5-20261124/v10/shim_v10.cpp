#include "tw2_probe_pch.h"
#include <map>
#include <string>
#include <cstdio>
extern "C" unsigned tw2_repair_count();
extern "C" uint32_t tw2_repair_address(unsigned);
extern "C" PPCFunc* tw2_repair_function(unsigned);
static std::map<uint32_t,uint8_t> ov; static uint64_t seed=0; static std::string log_;
static uint8_t hb(uint32_t a){uint64_t x=(a^seed)*0x9E3779B97F4A7C15ULL;x^=x>>29;x*=0xBF58476D1CE4E5B9ULL;x^=x>>32;
 uint8_t b=(uint8_t)x; uint64_t y=((a&~3u)^seed)*0xD6E8FEB86659FD93ULL;y^=y>>32; if(y%5<3){b=((a&3)==3)?(uint8_t)((y>>8)%5):0;} return b;}
// bias: words come out as plausible small values or pointers sometimes
#include <vector>
static std::vector<uint8_t> g_img; static bool g_imgl=false;
static bool code_range(uint32_t a){return (a>=0x82956D20&&a<0x82956D34)||(a>=0x829A6E90&&a<0x829A6F04)||(a>=0x829C3F40&&a<0x829C3FAC)||(a>=0x829C4058&&a<0x829C40C4)||(a>=0x82B58CE0&&a<0x82B58D58);}
static uint8_t codebyte(uint32_t a){if(!g_imgl){FILE*f=fopen("/tmp/e/phone-target-82472828/runtime-image.bin","rb");int c;while((c=fgetc(f))!=EOF)g_img.push_back((uint8_t)c);fclose(f);g_imgl=true;}return g_img[a-0x82000000];}
extern "C" uint64_t gmem_load(uint32_t a,int n){uint64_t v=0;for(int i=0;i<n;i++){auto it=ov.find(a+i);uint8_t b=it!=ov.end()?it->second:(code_range(a+i)?codebyte(a+i):hb(a+i));v=(v<<8)|b;}return v;}
extern "C" void gmem_store(uint32_t a,int n,uint64_t v){uint64_t v0=v;for(int i=n-1;i>=0;i--){ov[a+i]=(uint8_t)v;v>>=8;}char t[64];snprintf(t,64,"S%d@%08x=%llx\n",n,a,(unsigned long long)(v0&(n==8?~0ULL:((1ULL<<(8*n))-1))));log_+=t;}
extern "C" void gmem_reset(uint64_t s){ov.clear();seed=s;log_.clear();}
extern "C" const char* glog(){return log_.c_str();}
extern "C" void glog_add(const char*s){log_+=s;}
extern "C" uint32_t gstub_mix(uint32_t a,uint32_t r3){uint64_t x=((uint64_t)a<<32|r3)*0x9E3779B97F4A7C15ULL;return (uint32_t)(x>>32)^0x1234567u;}
extern "C" int gis_repair(uint32_t a){for(unsigned i=0;i<tw2_repair_count();++i)if(tw2_repair_address(i)==a)return 1;return 0;}
extern "C" void gcall(uint32_t a,PPCContext& ctx,uint8_t* base){
 for(unsigned i=0;i<tw2_repair_count();++i)if(tw2_repair_address(i)==a){char t[48];snprintf(t,48,"C%08x\n",a);log_+=t;tw2_repair_function(i)(ctx,base);return;}
 char t[160];snprintf(t,160,"X%08x %08x %08x %08x %08x\n",a,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32);log_+=t;ctx.r3.u64=gstub_mix(a,ctx.r3.u32);}
// regs: r0..r31(0-31), ctr(32), lr(33), cr0..7 lt,gt,eq (34..57)
extern "C" void grun(uint32_t addr,uint64_t* s){PPCContext c;memset(&c,0,sizeof c);Reg* r=&c.r0;for(int i=0;i<32;i++)r[i].u64=s[i];for(int i=0;i<14;i++)(&c.f0)[i].u64=s[58+i];c.xer.ca=(uint8_t)s[72];c.ctr.u64=s[32];c.lr=s[33];CRReg* cr=&c.cr0;for(int i=0;i<8;i++){cr[i].lt=s[34+3*i];cr[i].gt=s[35+3*i];cr[i].eq=s[36+3*i];}
 gcall(addr,c,nullptr);s[72]=c.xer.ca;for(int i=0;i<14;i++)s[58+i]=(&c.f0)[i].u64;for(int i=0;i<32;i++)s[i]=r[i].u64;s[32]=c.ctr.u64;s[33]=c.lr;for(int i=0;i<8;i++){s[34+3*i]=cr[i].lt;s[35+3*i]=cr[i].gt;s[36+3*i]=cr[i].eq;}}
