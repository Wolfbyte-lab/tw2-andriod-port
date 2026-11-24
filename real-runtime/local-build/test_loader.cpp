#include "plugin_loader.h"
#include <iostream>
int main(int argc,char** argv) {
  if(argc!=3)return 2;
  Tw2LocalPlugin plugin;std::string error;
  const bool expected=std::string(argv[2])=="accept";
  const bool loaded=plugin.Load(argv[1],error);
  if(loaded!=expected){std::cerr<<error<<"\n";return 1;}
  if(loaded){if(!plugin.descriptor()->entry)return 3;if(plugin.Load(argv[1],error))return 4;}
  std::cout<<(loaded?"synthetic plugin accepted, no game executed":"invalid plugin rejected")<<"\n";
}
