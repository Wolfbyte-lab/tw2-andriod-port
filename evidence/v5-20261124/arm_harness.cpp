#include "tw2_probe_pch.h"
#include <dlfcn.h>
#include <sys/mman.h>
#include <cstdio>
#include <vector>
#include <unistd.h>
#include <cstdlib>
static int real_main(int argc,char**argv){setvbuf(stdout,nullptr,_IONBF,0);puts("harness start");
  void* h=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
  if(!h){printf("dlopen failed: %s\n",dlerror());return 1;}
  auto count=(unsigned(*)())dlsym(h,"tw2_repair_count");auto addr=(uint32_t(*)(unsigned))dlsym(h,"tw2_repair_address");auto fn=(PPCFunc*(*)(unsigned))dlsym(h,"tw2_repair_function");
  if(!count||!addr||!fn){puts("descriptor symbols missing");return 2;}
  unsigned n=count();printf("count=%u\n",n);
  if(n<2||n>512){puts("count out of range");return 3;}
  uint32_t last=0;bool f1=false,f2=false,f3=false,f4=false;
  for(unsigned i=0;i<n;i++){uint32_t a=addr(i);auto*f=fn(i);if(!f||(a&3)||a<0x82340000||a>=0x833C4CEC||a<=last){printf("bad entry %u %08x\n",i,a);return 4;}last=a;f1|=a==0x82F71680;f2|=a==0x82472828;f3|=a==0x82AEF198;f4|=a==0x8289AEF0;}
  printf("descriptor ok required=%d%d%d new8289AEF0=%d\n",f1,f2,f3,f4);
  // real body execution: 0x82466160, guest memory mapped at base incl. the dispatch table
  size_t sz=0x82010000ULL;
  const uint64_t tbl=0x82000000ULL+0x1950000ULL; const uint64_t code_base=REX_CODE_BASE, code_size=REX_CODE_SIZE;
  size_t total=tbl+(code_size+REX_THUNK_RESERVE_SIZE)*2+0x1000;
  uint8_t* base=(uint8_t*)mmap(nullptr,total,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);
  if(base==MAP_FAILED){puts("mmap failed");return 5;}
  static int stub_calls=0;
  struct S{static void stub(PPCContext& c,uint8_t*){stub_calls++;c.r3.u64=0xABCD0001u;}};
  PPCFunc** slot=(PPCFunc**)(base+tbl+((uint64_t)0x82466180u-code_base)*2);*slot=S::stub;
  PPCFunc* f=nullptr;for(unsigned i=0;i<n;i++)if(addr(i)==0x82466160)f=fn(i);
  if(!f){puts("82466160 missing");return 6;}
  auto W=[&](uint32_t a,uint32_t v){*(uint32_t*)(base+a)=__builtin_bswap32(v);};
  uint32_t obj=0x00100000;
  base[obj+308]=0;W(obj+288,0x00200000);W(0x00200000+276,0xCAFEBABE);W(obj+304,0x11111111);
  PPCContext ctx;memset(&ctx,0,sizeof ctx);ctx.r3.u64=obj;f(ctx,base);printf("case A r3=%08x stub_calls=%d expect cafebabe,0\n",ctx.r3.u32,stub_calls);int bad=ctx.r3.u32!=0xCAFEBABE||stub_calls!=0;
  base[obj+308]=1;memset(&ctx,0,sizeof ctx);ctx.r3.u64=obj;f(ctx,base);printf("case B r3=%08x stub_calls=%d expect abcd0001,1\n",ctx.r3.u32,stub_calls);bad|=ctx.r3.u32!=0xABCD0001u||stub_calls!=1;
  W(obj+288,0);base[obj+308]=0;memset(&ctx,0,sizeof ctx);ctx.r3.u64=obj;f(ctx,base);printf("case C r3=%08x stub_calls=%d expect abcd0001,2\n",ctx.r3.u32,stub_calls);bad|=ctx.r3.u32!=0xABCD0001u||stub_calls!=2;
  printf(bad?"EXEC FAIL\n":"exec ok\n");return bad;
}

__attribute__((constructor)) static void ctor(){const char* p=getenv("HARNESS_SO");if(!p)return;char* av[2]={(char*)"h",(char*)p};int rc=real_main(2,av);fflush(stdout);_exit(rc);}
