#include <rex/runtime.h>
#include <rex/system/xthread.h>
#include <rex/logging.h>
#include <rex/kernel/init.h>
#include <rex/system/function_dispatcher.h>
#include "tw2_probe_init.h"
#include <iostream>
#include <atomic>
#include <sys/prctl.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <sys/syscall.h>
#include <cerrno>
#include <thread>
#include <chrono>
static std::atomic<unsigned> target_calls{0};
extern "C" void sub_82D7D668(PPCContext&,uint8_t*);
static void TargetObserved(PPCContext& ctx,uint8_t* base) {
 auto n=target_calls.fetch_add(1);if(n==0)std::cout<<"OBSERVED_RECOVERED_TARGET_ENTER"<<std::endl;
 sub_82D7D668(ctx,base);
}
static void EntryObserved(PPCContext& ctx,uint8_t* base) {
 std::cout<<"ACTUAL_XSTART_ENTER, calling generated body now; not gameplay"<<std::endl;
 xstart(ctx,base);
 std::cout<<"ACTUAL_XSTART_RETURNED; not gameplay"<<std::endl;
}
static bool DenyNetwork() {
 sock_filter code[]={BPF_STMT(BPF_LD|BPF_W|BPF_ABS,0),
 BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_socket,0,1),BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ERRNO|EPERM),
 BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_connect,0,1),BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ERRNO|EPERM),
 BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW)};
 sock_fprog prog={static_cast<unsigned short>(sizeof(code)/sizeof(code[0])),code};
 return prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)==0 && prctl(PR_SET_SECCOMP,SECCOMP_MODE_FILTER,&prog)==0;
}
int main(int argc,char**argv) {
 if(argc!=3)return 2;
 if(!DenyNetwork()){std::cerr<<"Network isolation unavailable; refusing guest start"<<std::endl;return 7;}
 rex::InitLoggingEarly();
 rex::Runtime runtime(argv[1],argv[2]);
 rex::RuntimeConfig config;config.tool_mode=true;config.kernel_init=rex::kernel::InitializeKernel;
 auto status=runtime.Setup(PPCImageConfig,std::move(config));
 std::cout<<"setup_with_exact_registry="<<std::hex<<status<<std::endl;
 if(status)return 3;
 std::cout<<"entry_registered="<<(runtime.function_dispatcher()->GetFunction(0x82880808)!=nullptr)<<std::endl;
 status=runtime.LoadXexImage("game:\\default.xex");
 std::cout<<"load="<<std::hex<<status<<std::endl;
 if(status)return 4;
 if(!runtime.function_dispatcher()->SetFunction(0x82880808,&EntryObserved))return 8;
 runtime.function_dispatcher()->SetFunction(0x82D7D668,&TargetObserved);
 auto thread=runtime.PrepareModuleLaunch();
 std::cout<<"module_prepared="<<bool(thread)<<std::endl;
 if(!thread)return 5;
 auto resumed=thread->Resume();
 std::cout<<"resume_status="<<std::hex<<resumed<<std::endl;
 std::this_thread::sleep_for(std::chrono::seconds(8));
 std::cout<<"recovered_target_calls="<<std::dec<<target_calls.load()<<std::endl;
 std::cout<<"BOUNDED_PROBE_END; no gameplay conclusion"<<std::endl;
 std::_Exit(0);
}
