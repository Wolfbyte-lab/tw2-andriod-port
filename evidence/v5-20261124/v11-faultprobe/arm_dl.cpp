#include "tw2_probe_pch.h"
#include <dlfcn.h>
#include <cstdlib>
#include <unistd.h>
__attribute__((constructor(65000))) static void ctor(){ const char* p=getenv("HARNESS_DL"); if(!p)return; setvbuf(stdout,nullptr,_IONBF,0);
 void* h=dlopen(p,RTLD_NOW|RTLD_LOCAL); printf("dlopen=%p count=%u\n",h,h?((unsigned(*)())dlsym(h,"tw2_repair_count"))():0);
 REXSYS_INFO("direct log line from harness");
 *(volatile int*)8=1; puts("NOT REACHED"); _exit(0);}
