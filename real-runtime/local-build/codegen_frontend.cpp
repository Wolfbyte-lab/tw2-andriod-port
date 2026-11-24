// Generic compiler frontend only. No input executable or generated game code.
#include <rex/codegen/project_recompiler.h>
#include <rex/logging.h>
#include <iostream>
struct LocalProgress final : rex::codegen::ProgressReporter {
  void moduleStarted(std::string_view name,std::size_t index,std::size_t total) override {std::cerr<<"Module "<<index+1<<"/"<<total<<" "<<name<<std::endl;}
  void phaseChanged(std::string_view name) override {std::cerr<<"Codegen phase "<<name<<std::endl;}
  void moduleFinished(std::chrono::milliseconds elapsed) override {std::cerr<<"Module completed in "<<elapsed.count()<<"ms"<<std::endl;}
  void projectPhaseStarted(std::string_view name) override {std::cerr<<"Project phase "<<name<<std::endl;}
  void projectPhaseFinished() override {}
};
int main(int argc,char** argv) {
  if(argc!=2) { std::cerr<<"Expected one local manifest path\n"; return 2; }
  rex::InitLoggingEarly();
  auto manifest=rex::codegen::ManifestConfig::Load(argv[1]);
  if(!manifest) { std::cerr<<"Manifest rejected\n"; return 3; }
  rex::codegen::ProjectRecompiler recompiler(std::move(*manifest));
  rex::codegen::ProjectRecompilerOptions options;
  LocalProgress progress; options.reporter=&progress; options.ignoreStamp=true; options.sdkVersion="0.10.0-owner-android";
  auto result=recompiler.Run(options);
  if(!result) { std::cerr<<"Local codegen failed, no launch: "<<result.error().message<<"\n"; return 1; }
  std::cout<<"Local codegen complete; not native compilation or gameplay\n";
}
