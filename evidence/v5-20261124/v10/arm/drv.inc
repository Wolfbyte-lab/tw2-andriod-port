// Shared deterministic driver. Needs: setw(addr,val), getw(addr), callfn(fnptr,ctx) -> returns last stub target, in the including file.
static uint64_t xs=0x9E3779B97F4A7C15ULL;
static uint64_t rnd(){xs^=xs<<13;xs^=xs>>7;xs^=xs<<17;return xs;}
static const uint32_t POOL=0x00100000,POOLW=0x180;
static void fillpool(uint64_t seed){xs=seed*0x2545F4914F6CDD1DULL+1;for(uint32_t i=0;i<POOLW;i++){uint64_t r=rnd();uint32_t v;switch(r%4){case 0:v=POOL+4*(uint32_t)((r>>8)%0x100);break;case 1:v=(uint32_t)((r>>8)%7);break;case 2:v=(uint32_t)((r>>8)%0x80);break;default:v=(uint32_t)(r>>16)&0x1ff;}setw(POOL+4*i,v);}}
static void dumpctx(const char* tag,PPCContext& c,uint32_t tgt){
 printf("%s r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x ctr=%llx ca=%d tgt=%08x cr=",tag,c.r3.u32,c.r4.u32,c.r5.u32,c.r6.u32,c.r7.u32,c.r8.u32,c.r9.u32,c.r10.u32,c.r11.u32,c.r12.u32,(unsigned long long)c.ctr.u64,(int)c.xer.ca,tgt);
 decltype(&c.cr0) cr[8]={&c.cr0,&c.cr1,&c.cr2,&c.cr3,&c.cr4,&c.cr5,&c.cr6,&c.cr7};for(int i=0;i<8;i++)printf("%d%d%d%d",(int)cr[i]->lt,(int)cr[i]->gt,(int)cr[i]->eq,(int)cr[i]->so);
 uint32_t h=2166136261u;for(uint32_t i=0;i<POOLW;i++){h^=getw(POOL+4*i);h*=16777619u;}printf(" pool=%08x\n",h);}
static void runcases(PPCFunc* f,uint32_t start,int N){
 for(int k=0;k<N;k++){fillpool(start*131u+k);PPCContext c;memset(&c,0,sizeof c);
  c.r3.u64=POOL+4*(uint32_t)(rnd()%0x80);c.r4.u64=(start==0x82B58CE0)?(uint32_t)((uint32_t[]){0xf,0x15,0x24,0x1c,0x1d,0x0,(uint32_t)(rnd()%0x60)}[rnd()%7]):(start==0x829A6E90)?(uint32_t)(rnd()%7):(start==0x829C3F40||start==0x829C4058)?(uint32_t)(50+rnd()%10):(uint32_t)(rnd()%0x60);
  c.r5.u64=POOL+4*(uint32_t)(rnd()%0x80);c.r6.u64=(uint32_t)(rnd()%0x40);c.r7.u64=POOL+4*(uint32_t)(rnd()%0x80);c.r10.u64=(uint32_t)(rnd()%4);c.r11.u64=POOL+4*(uint32_t)(rnd()%0x80);c.ctr.u64=rnd()%9;
  decltype(&c.cr0) cr[8]={&c.cr0,&c.cr1,&c.cr2,&c.cr3,&c.cr4,&c.cr5,&c.cr6,&c.cr7};for(int i=0;i<8;i++){uint64_t r=rnd();cr[i]->lt=r&1;cr[i]->gt=(r>>1)&1;cr[i]->eq=(r>>2)&1;cr[i]->so=0;}
  c.xer.ca=rnd()&1;
  uint32_t t=callfn(f,c);char tag[32];snprintf(tag,32,"%08X#%d",start,k);dumpctx(tag,c,t);}}
