// Generic compiler frontend only. No input executable or generated game code.
#include <rex/codegen/project_recompiler.h>
#include <rex/logging.h>
#include <iostream>
int main(int argc,char** argv) {
  if(argc!=2) { std::cerr<<"Expected one local manifest path\n"; return 2; }
  rex::InitLoggingEarly();
  auto manifest=rex::codegen::ManifestConfig::Load(argv[1]);
  if(!manifest) { std::cerr<<"Manifest rejected\n"; return 3; }
  rex::codegen::ProjectRecompiler recompiler(std::move(*manifest));
  rex::codegen::ProjectRecompilerOptions options;
  options.ignoreStamp=true; options.sdkVersion="0.10.0-owner-android";
  auto result=recompiler.Run(options);
  if(!result) { std::cerr<<"Local codegen failed, no launch\n"; return 1; }
  std::cout<<"Local codegen complete; not native compilation or gameplay\n";
}
