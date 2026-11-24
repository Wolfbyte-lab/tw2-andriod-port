#include "tw2_probe_pch.h"
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <cstdio>
#include <unistd.h>
#include <cstdlib>
static uint8_t* gbase;static uint32_t g_tgt;
static void setw(uint32_t a,uint32_t v){*(uint32_t*)(gbase+a)=__builtin_bswap32(v);}
static uint32_t getw(uint32_t a){return __builtin_bswap32(*(uint32_t*)(gbase+a));}
static uint32_t mix(uint32_t a,uint32_t r3){uint64_t x=((uint64_t)a<<32|r3)*0x9E3779B97F4A7C15ULL;return (uint32_t)(x>>32)^0x1234567u;}
template<uint32_t A> static void stubf(PPCContext& c,uint8_t*){g_tgt=A;c.r3.u64=mix(A,c.r3.u32);}
static uint32_t callfn(PPCFunc* f,PPCContext& c){g_tgt=0;f(c,gbase);return g_tgt;}
#include "drv.inc"
static const uint32_t RANGES[5][2]={{0x82956D20,0x82956D34},{0x829A6E90,0x829A6F04},{0x829C3F40,0x829C3FAC},{0x829C4058,0x829C40C4},{0x82B58CE0,0x82B58D58}};
static int real_main(int argc,char**argv){setvbuf(stdout,nullptr,_IONBF,0);puts("interp harness start");
  void* h=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);if(!h){printf("dlopen failed: %s\n",dlerror());return 1;}
  auto count=(unsigned(*)())dlsym(h,"tw2_repair_count");auto addr=(uint32_t(*)(unsigned))dlsym(h,"tw2_repair_address");auto fn=(PPCFunc*(*)(unsigned))dlsym(h,"tw2_repair_function");
  const uint64_t tbl=0x82000000ULL+0x1950000ULL;size_t total=tbl+((uint64_t)REX_CODE_SIZE+REX_THUNK_RESERVE_SIZE)*2+0x1000;
  if(total<0x110000000ULL)total=0x110000000ULL;gbase=(uint8_t*)mmap(nullptr,total,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);if(gbase==MAP_FAILED){puts("mmap failed");return 5;}
  // real guest code words
  FILE* fi=fopen(getenv("TW2_IMAGE"),"rb");if(!fi){puts("no image");return 6;}
  for(int r=0;r<5;r++){fseek(fi,RANGES[r][0]-0x82000000,SEEK_SET);for(uint32_t a=RANGES[r][0];a<RANGES[r][1];a+=4){uint32_t w;fread(&w,4,1,fi);*(uint32_t*)(gbase+a)=w;}}
  // outside targets: stubs in dispatch table
  #define SLOT(A) *(PPCFunc**)(gbase+tbl+((uint64_t)(A)-REX_CODE_BASE)*2)=stubf<A>;
  SLOT(0x82956D34)SLOT(0x82956D44)SLOT(0x829A6F04)SLOT(0x829A6F0C)SLOT(0x829A6F18)SLOT(0x829C3FAC)SLOT(0x829C3FB4)SLOT(0x829C3FC0)SLOT(0x829C40C4)SLOT(0x829C40CC)SLOT(0x829C40D8)SLOT(0x82B58D58)
  unsigned n=count();int N=atoi(getenv("TW2_N")?getenv("TW2_N"):"64");
  for(int r=0;r<5;r++){PPCFunc*f=nullptr;for(unsigned i=0;i<n;i++)if(addr(i)==RANGES[r][0])f=fn(i);if(!f){printf("missing %08x\n",RANGES[r][0]);return 7;}
    for(uint32_t a=0;a<0x1000;a+=4)setw(a,0);runcases(f,RANGES[r][0],N);}
  // rejection cases: patch one word of a range with an unsupported pattern, run in a forked child
  struct Rej{const char* name;int range;uint32_t off;uint32_t word;};
  Rej rej[]={{"unsupported-opcode",0,0,0x7C0004AC},{"unsupported-BO",1,0,0x41A00010},{"bdnz-outside-range",2,0,0x42000100},{"lwz-ra0",3,0,0x80000010},{"empty-op-xo",1,4,0x7C000026},{"addis-ra-nonzero",4,0x38,0x3D2A0001},{"b-out-of-range",4,0x3C,0x4BFFF000},{"beqlr-not-blr",4,0x34,0x4D820020},{"b-lk",4,0x3C,0x48000019},{"or-rc",4,0,0x7C6B1B79}};
  for(auto&q:rej){uint32_t a=RANGES[q.range][0]+q.off;uint32_t old=*(uint32_t*)(gbase+a);*(uint32_t*)(gbase+a)=__builtin_bswap32(q.word);
    PPCFunc*f=nullptr;for(unsigned i=0;i<n;i++)if(addr(i)==RANGES[q.range][0])f=fn(i);
    fflush(stdout);pid_t p=fork();if(p==0){freopen("/dev/null","w",stderr);fillpool(1);PPCContext c;memset(&c,0,sizeof c);c.r3.u64=POOL;g_tgt=0;f(c,gbase);_exit(g_tgt?97:96);}
    int st=0;waitpid(p,&st,0);printf("REJECT %s: %s status=%d sig=%d\n",q.name,(WIFSIGNALED(st)||(WIFEXITED(st)&&WEXITSTATUS(st)!=96&&WEXITSTATUS(st)!=97))?"stopped-before-execution":(WIFEXITED(st)?"RAN":"?"),WIFEXITED(st)?WEXITSTATUS(st):-1,WIFSIGNALED(st)?WTERMSIG(st):0);
    *(uint32_t*)(gbase+a)=old;}
  puts("interp done");return 0;}
__attribute__((constructor)) static void ctor(){const char* p=getenv("HARNESS_SO");if(!p)return;char* av[2]={(char*)"h",(char*)p};int rc=real_main(2,av);fflush(stdout);_exit(rc);}
