#include <rex/runtime.h>
#include <rex/logging.h>
#include <rex/kernel/init.h>
#include <rex/system/function_dispatcher.h>
#include "tw2_probe_init.h"
#include <iostream>
int main(int argc,char**argv) {
 if(argc!=3)return 2;
 rex::InitLoggingEarly();
 rex::Runtime runtime(argv[1],argv[2]);
 rex::RuntimeConfig config;config.tool_mode=true;config.kernel_init=rex::kernel::InitializeKernel;
 auto status=runtime.Setup(PPCImageConfig,std::move(config));
 std::cout<<"setup_with_exact_registry="<<std::hex<<status<<std::endl;
 if(status)return 3;
 std::cout<<"entry_registered="<<(runtime.function_dispatcher()->GetFunction(0x82880808)!=nullptr)<<std::endl;
 status=runtime.LoadXexImage("game:\\default.xex");
 std::cout<<"load="<<std::hex<<status<<"; no module prepared or guest thread executed"<<std::endl;
 runtime.Shutdown();return status?4:0;
}
