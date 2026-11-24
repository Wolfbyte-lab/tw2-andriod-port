#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
struct XERRegister{uint8_t so=0,ov=0,ca=0;};
struct CRReg{uint8_t lt=0,gt=0,eq=0,so=0,un=0;
 template<typename T> void compare(T l,T r,const XERRegister& x){lt=l<r;gt=l>r;eq=l==r;so=x.so;}
};
union Reg{uint64_t u64;int64_t s64;uint32_t u32;int32_t s32;uint16_t u16;int16_t s16;uint8_t u8;int8_t s8;double f64;float f32;};
struct FPSCR{void disableFlushMode(){} void enableFlushMode(){} };
struct PPCContext{Reg r0,r1,r2,r3,r4,r5,r6,r7,r8,r9,r10,r11,r12,r13,r14,r15,r16,r17,r18,r19,r20,r21,r22,r23,r24,r25,r26,r27,r28,r29,r30,r31;
 Reg f0,f1,f2,f3,f4,f5,f6,f7,f8,f9,f10,f11,f12,f13;Reg ctr;uint64_t lr;XERRegister xer;CRReg cr0,cr1,cr2,cr3,cr4,cr5,cr6,cr7;FPSCR fpscr;};
typedef void PPCFunc(PPCContext&,uint8_t*);
extern "C" uint64_t gmem_load(uint32_t,int);
extern "C" void gmem_store(uint32_t,int,uint64_t);
extern "C" void gcall(uint32_t,PPCContext&,uint8_t*);
#define REX_FUNC_PROLOGUE()
#define DEFINE_REX_FUNC(n) extern "C" void n(PPCContext& ctx,uint8_t* base)
#define DECLARE_REX_FUNC(n) extern "C" void n(PPCContext& ctx,uint8_t* base)
#define REX_LOAD_U8(x) ((uint8_t)gmem_load((uint32_t)(x),1))
#define REX_LOAD_U16(x) ((uint16_t)gmem_load((uint32_t)(x),2))
#define REX_LOAD_U32(x) ((uint32_t)gmem_load((uint32_t)(x),4))
#define REX_LOAD_U64(x) ((uint64_t)gmem_load((uint32_t)(x),8))
#define REX_STORE_U8(x,v) gmem_store((uint32_t)(x),1,(uint8_t)(v))
#define REX_STORE_U16(x,v) gmem_store((uint32_t)(x),2,(uint16_t)(v))
#define REX_STORE_U32(x,v) gmem_store((uint32_t)(x),4,(uint32_t)(v))
#define REX_STORE_U64(x,v) gmem_store((uint32_t)(x),8,(uint64_t)(v))
#define REX_CALL_INDIRECT_FUNC(x) gcall((uint32_t)(x),ctx,base)
typedef Reg PPCRegister;
static inline uint64_t tw2_rotl64(uint64_t x,int n){n&=63;return n?(x<<n)|(x>>(64-n)):x;}
static inline uint32_t tw2_rotl32(uint32_t x,int n){n&=31;return n?(x<<n)|(x>>(32-n)):x;}
#define __builtin_rotateleft64 tw2_rotl64
#define __builtin_rotateleft32 tw2_rotl32
template<typename... A> static inline void ppc_trap(A...){}
