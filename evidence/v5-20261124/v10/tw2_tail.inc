// Generic bounded interpreter for guest methods whose code is split across registered entries
// (conditional tail calls). Reads guest instruction words from loaded guest memory at run time.
// Contains no game code. Unsupported patterns are rejected before any instruction executes.
static inline auto& tw2t_r(PPCContext& ctx,unsigned i){switch(i){case 0:return ctx.r0;case 1:return ctx.r1;case 2:return ctx.r2;case 3:return ctx.r3;case 4:return ctx.r4;case 5:return ctx.r5;case 6:return ctx.r6;case 7:return ctx.r7;case 8:return ctx.r8;case 9:return ctx.r9;case 10:return ctx.r10;case 11:return ctx.r11;case 12:return ctx.r12;case 13:return ctx.r13;case 14:return ctx.r14;case 15:return ctx.r15;case 16:return ctx.r16;case 17:return ctx.r17;case 18:return ctx.r18;case 19:return ctx.r19;case 20:return ctx.r20;case 21:return ctx.r21;case 22:return ctx.r22;case 23:return ctx.r23;case 24:return ctx.r24;case 25:return ctx.r25;case 26:return ctx.r26;case 27:return ctx.r27;case 28:return ctx.r28;case 29:return ctx.r29;case 30:return ctx.r30;case 31:return ctx.r31; default:__builtin_trap();}}
static inline auto& tw2t_cr(PPCContext& ctx,unsigned i){switch(i){case 0:return ctx.cr0;case 1:return ctx.cr1;case 2:return ctx.cr2;case 3:return ctx.cr3;case 4:return ctx.cr4;case 5:return ctx.cr5;case 6:return ctx.cr6;case 7:return ctx.cr7; default:__builtin_trap();}}
static inline int32_t tw2t_sx(uint32_t v){return (int32_t)(int16_t)(v&0xffff);}
static inline bool tw2t_cond(PPCContext& ctx,uint32_t bo,uint32_t bi,bool& ok){auto& c=tw2t_cr(ctx,bi>>2);uint32_t b=bi&3;bool v=b==0?c.lt:b==1?c.gt:b==2?c.eq:c.so;ok=true;if(bo==12)return v;if(bo==4)return !v;ok=false;return false;}
// Returns 0 if the range decodes entirely within the supported subset, else the offending address.
static uint32_t tw2t_validate(PPCContext& ctx,uint8_t* base,uint32_t T,uint32_t E){
 if(E<=T||((E-T)&3)||(E-T)>0x200)return T;
 for(uint32_t a=T;a<E;a+=4){uint32_t x=REX_LOAD_U32(a);uint32_t op=x>>26,ra=(x>>16)&31;
  switch(op){
   case 32:case 36:if(ra==0)return a;break;
   case 14:break;
   case 15:if(ra)return a;break;
   case 18:{if((x&3)||(x&0x3fffffc)==0)return a;uint32_t d=x&0x3fffffc;if(d&0x2000000)d|=0xFC000000u;uint32_t t=a+d;if(!(t>=T&&t<E))return a;break;}
   case 19:if(((x>>1)&0x3ff)!=16||((x>>21)&31)!=20||(x&1)||((x>>11)&3))return a;break;
   case 13:if(!(tw2t_sx(x)<0))return a;break;
   case 10:case 11:if((x>>21)&3)return a;break;
   case 31:{uint32_t xo=(x>>1)&0x3ff;if(xo==32){if(((x>>21)&3)||(x&1))return a;}else if(xo==444){if(x&1)return a;}else if(xo==467){if(((x>>11)&0x3ff)!=288)return a;}else return a;break;}
   case 21:{uint32_t mb=(x>>6)&31,me=(x>>1)&31;if((x&1)||mb>me)return a;break;}
   case 16:{if(x&3)return a;uint32_t bo=(x>>21)&31,bi=(x>>16)&31;uint32_t t=a+(uint32_t)tw2t_sx(x&0xfffc);bool in=t>=T&&t<E;bool ok;tw2t_cond(ctx,bo,bi,ok);if(bo==16){if(!in)return a;}else if(!ok)return a;break;}
   default:return a;
  }}
 return 0;}
static void tw2t_run(PPCContext& ctx,uint8_t* base,uint32_t T,uint32_t E){
 uint32_t bad=tw2t_validate(ctx,base,T,E);
 if(bad){REX_FATAL("Tail-method lowering rejected unsupported pattern in guest range {:08X}-{:08X} at {:08X}",T,E,bad);}
 uint32_t a=T;
 while(a<E){uint32_t x=REX_LOAD_U32(a);uint32_t op=x>>26,rd=(x>>21)&31,ra=(x>>16)&31,rb=(x>>11)&31;int32_t imm=tw2t_sx(x);
  switch(op){
   case 32:tw2t_r(ctx,rd).u64=REX_LOAD_U32(tw2t_r(ctx,ra).u32+imm);break;
   case 36:REX_STORE_U32(tw2t_r(ctx,ra).u32+imm,tw2t_r(ctx,rd).u32);break;
   case 15:tw2t_r(ctx,rd).s64=(int64_t)(int32_t)((uint32_t)(x&0xffff)<<16);break;
   case 18:{uint32_t d=x&0x3fffffc;if(d&0x2000000)d|=0xFC000000u;a=a+d;continue;}
   case 19:return;
   case 14:if(ra)tw2t_r(ctx,rd).s64=tw2t_r(ctx,ra).s64+imm;else tw2t_r(ctx,rd).s64=imm;break;
   case 13:ctx.xer.ca=tw2t_r(ctx,ra).u32>(uint32_t)(-imm-1);tw2t_r(ctx,rd).s64=tw2t_r(ctx,ra).s64+imm;tw2t_cr(ctx,0).compare<int32_t>(tw2t_r(ctx,rd).s32,0,ctx.xer);break;
   case 10:tw2t_cr(ctx,(x>>23)&7).compare<uint32_t>(tw2t_r(ctx,ra).u32,x&0xffff,ctx.xer);break;
   case 11:tw2t_cr(ctx,(x>>23)&7).compare<int32_t>(tw2t_r(ctx,ra).s32,imm,ctx.xer);break;
   case 31:if(((x>>1)&0x3ff)==444)tw2t_r(ctx,ra).u64=tw2t_r(ctx,rd).u64|tw2t_r(ctx,rb).u64;else if(((x>>1)&0x3ff)==32)tw2t_cr(ctx,(x>>23)&7).compare<uint32_t>(tw2t_r(ctx,ra).u32,tw2t_r(ctx,rb).u32,ctx.xer);else ctx.ctr.u64=tw2t_r(ctx,rd).u64;break;
   case 21:{uint32_t sh=(x>>11)&31,mb=(x>>6)&31,me=(x>>1)&31;uint64_t m=0;for(uint32_t i=mb;i<=me;i++)m|=1ULL<<(31-i);auto& s=tw2t_r(ctx,rd);tw2t_r(ctx,ra).u64=__builtin_rotateleft64(s.u32|(s.u64<<32),sh)&m;break;}
   case 16:{uint32_t bo=rd,bi=ra;uint32_t t=a+(uint32_t)tw2t_sx(x&0xfffc);bool c;
    if(bo==16){--ctx.ctr.u64;c=ctx.ctr.u32!=0;}else{bool ok;c=tw2t_cond(ctx,bo,bi,ok);}
    if(c){if(t>=T&&t<E){a=t;continue;}REX_CALL_INDIRECT_FUNC(t);return;}
    break;}
  }
  a+=4;}
 REX_CALL_INDIRECT_FUNC(E);}
