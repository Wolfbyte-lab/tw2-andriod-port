#include "plugin_api.h"
// Non-dereferenceable sentinel proves loader validates layout only, not execution.
static void SyntheticEntry(PPCContext&,uint8_t*) {}
static const rex::PPCImageInfo image{0x82340000,0x1084CEC,0x82000000,0x1950000,reinterpret_cast<const PPCFuncMapping*>(1)};
extern "C" const Tw2LocalPluginV1* tw2_get_local_plugin_v1() {
#ifdef INVALID_PLUGIN
  static const Tw2LocalPluginV1 descriptor{2,sizeof(Tw2LocalPluginV1),"wrong",&image,&SyntheticEntry};
#else
  static const Tw2LocalPluginV1 descriptor{1,sizeof(Tw2LocalPluginV1),
    "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0",&image,&SyntheticEntry};
#endif
  return &descriptor;
}
