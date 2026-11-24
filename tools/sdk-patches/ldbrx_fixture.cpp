#include <cassert>
#include <filesystem>
#include <vector>
#include <rex/codegen/codegen_context.h>
#include <rex/codegen/codegen_writer.h>
#include <rex/codegen/test_support.h>
#include <rex/logging.h>
int main(int argc,char**argv){
 rex::InitLoggingEarly();std::vector<uint8_t> bytes;
 // ldbrx r3,0,r4; blr. RA=0 must not read r0.
 bytes={0x7c,0x60,0x24,0x28,0x4e,0x80,0,0x20};
 rex::codegen::TestModule module;module.Load(0x82000000,bytes.data(),bytes.size());
 rex::codegen::RecompilerConfig cfg;cfg.projectName="fixture";cfg.outDirectoryPath="generated";
 auto ctx=rex::codegen::CodegenContext::Create(rex::codegen::BinaryView::fromModule(module),std::move(cfg));
 ctx.setConfigDir(argv[1]);ctx.analysisState().format="xex";ctx.analysisState().entryPoint=0x82000000;ctx.analysisState().loadAddress=0x82000000;ctx.analysisState().imageSize=bytes.size();
 for(int i=0;i<1;i++){uint32_t a=0x82000000+i*8;auto*n=ctx.graph.addFunction(a,8,rex::codegen::FunctionAuthority::DISCOVERED,true);n->discover({{a,8}},{},{});n->seal();}
 rex::codegen::CodegenWriter first(ctx);assert(first.write(false));assert(!first.writtenFiles().empty());
 rex::codegen::CodegenWriter second(ctx);assert(second.write(false));assert(second.writtenFiles().empty());
}
