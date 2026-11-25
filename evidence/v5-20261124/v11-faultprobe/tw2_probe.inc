// Diagnostic only. Contains no game code. Registered after the runtime's own handlers, so it is
// reached only for access violations that every earlier handler declined. It never handles a fault
// and always returns false: the original crash behaviour is unchanged.
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <rex/exception_handler.h>
#include <rex/logging/macros.h>
#ifdef TW2P_TEST
#define TW2P_LOG(...) (fputs(fmt::format(__VA_ARGS__).c_str(),stdout),fputs("\n",stdout))
#else
#define TW2P_LOG(...) REXSYS_ERROR(__VA_ARGS__)
#endif
namespace {
int tw2p_pipe[2]={-1,-1};
volatile int tw2p_busy=0;
volatile int tw2p_count=0;
// Reads 16 bytes without dereferencing: the kernel reports EFAULT instead of raising a signal.
bool tw2p_read16(uint64_t addr,uint64_t out[2]){
 if(tw2p_pipe[1]<0||!addr||(addr&7))return false;
 ssize_t w=write(tw2p_pipe[1],reinterpret_cast<const void*>(addr),16);
 if(w!=16){ char junk[64]; if(w>0)while(read(tw2p_pipe[0],junk,sizeof junk)>0){} return false; }
 return read(tw2p_pipe[0],out,16)==16;
}
void tw2p_sym(uint64_t pc,char* out,size_t n){
 Dl_info i;memset(&i,0,sizeof i);
 if(pc&&dladdr(reinterpret_cast<void*>(pc),&i)&&i.dli_fname){
  const char* f=strrchr(i.dli_fname,'/');f=f?f+1:i.dli_fname;
  uint64_t off=pc-reinterpret_cast<uint64_t>(i.dli_fbase);
  if(i.dli_sname)snprintf(out,n,"%s+0x%llx [%s+0x%llx]",i.dli_sname,(unsigned long long)(pc-reinterpret_cast<uint64_t>(i.dli_saddr)),f,(unsigned long long)off);
  else snprintf(out,n,"[%s+0x%llx]",f,(unsigned long long)off);
 } else snprintf(out,n,"unmapped");
}
bool tw2p_handler(rex::arch::Exception* ex,void*){
 if(!ex||ex->code()!=rex::arch::Exception::Code::kAccessViolation)return false;
 if(tw2p_count>=4||__sync_lock_test_and_set(&tw2p_busy,1))return false;
 __sync_fetch_and_add(&tw2p_count,1);
 auto* c=ex->thread_context();
 if(c){
  char b[224];
  tw2p_sym(c->pc,b,sizeof b);
  TW2P_LOG("FAULTPROBE unhandled op={} addr=0x{:X} pc=0x{:X} {}",(int)ex->access_violation_operation(),(unsigned long long)ex->fault_address(),(unsigned long long)c->pc,b);
  tw2p_sym(c->x[30],b,sizeof b);
  TW2P_LOG("FAULTPROBE lr=0x{:X} {} sp=0x{:X} x0=0x{:X} x1=0x{:X} x2=0x{:X}",(unsigned long long)c->x[30],b,(unsigned long long)c->sp,(unsigned long long)c->x[0],(unsigned long long)c->x[1],(unsigned long long)c->x[2]);
  uint64_t sp=c->sp,fp=c->x[29];
  for(int k=0;k<16;k++){
   if(!fp||(fp&15)||fp<sp||fp-sp>0x400000)break;
   uint64_t fr[2];if(!tw2p_read16(fp,fr))break;
   tw2p_sym(fr[1],b,sizeof b);TW2P_LOG("FAULTPROBE frame{} ret=0x{:X} {}",k,(unsigned long long)fr[1],b);
   if(fr[0]<=fp)break;fp=fr[0];
  }
 }
 __sync_lock_release(&tw2p_busy);
 return false;
}
}
__attribute__((constructor(101))) static void tw2p_install(){
 if(pipe2(tw2p_pipe,O_NONBLOCK|O_CLOEXEC)!=0){tw2p_pipe[0]=tw2p_pipe[1]=-1;}
 rex::arch::ExceptionHandler::Install(&tw2p_handler,nullptr);
}
