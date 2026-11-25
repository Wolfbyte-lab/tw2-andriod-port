#define TW2P_TEST 1
#include "tw2_probe_pch.h"
#include <sys/mman.h>
#include <sys/wait.h>
#include <cstdlib>
#include "tw2_probe.inc"
static bool early(rex::arch::Exception* ex,void*){ // stands in for the runtime's mmio/guest-physical handler
 if(ex->code()!=rex::arch::Exception::Code::kAccessViolation)return false;
 uint64_t a=ex->fault_address();static uint8_t* pg=nullptr;(void)pg;
 extern uint8_t* g_pg; if(a>=(uint64_t)g_pg&&a<(uint64_t)g_pg+4096){mprotect(g_pg,4096,PROT_READ|PROT_WRITE);return true;}return false;}
uint8_t* g_pg;
__attribute__((noinline)) static void inner(volatile int* p){*p=1;}
__attribute__((noinline)) static void outer(volatile int* p){inner(p);asm volatile(""); }
static void run(){
 setvbuf(stdout,nullptr,_IONBF,0);
 // order: "runtime" handler first, probe (constructor) already ran before main -> reinstall order test
 rex::arch::ExceptionHandler::Uninstall(&tw2p_handler,nullptr);
 rex::arch::ExceptionHandler::Install(&early,nullptr);
 rex::arch::ExceptionHandler::Install(&tw2p_handler,nullptr);
 g_pg=(uint8_t*)mmap(nullptr,4096,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 *(volatile int*)g_pg=5; printf("handled fault resumed ok, probe lines so far: %d\n",(int)tw2p_count);
 // bogus frame chain safety
 uint64_t tmp[2]; printf("safe read null=%d bad=0x10=%d unaligned=%d\n",(int)tw2p_read16(0,tmp),(int)tw2p_read16(0x10,tmp),(int)tw2p_read16(0x1001,tmp));
 uint64_t good[2]={1,2};printf("safe read ok=%d\n",(int)tw2p_read16((uint64_t)good,tmp));
 puts("now unhandled null write");
 outer((volatile int*)8);
 puts("NOT REACHED");
}
__attribute__((constructor(65000))) static void ctor(){ if(!getenv("HARNESS_PROBE"))return; run(); _exit(0);}
