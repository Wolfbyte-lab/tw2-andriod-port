// Compile ON DEVICE with locally generated sources, never distribute its output.
#include "plugin_api.h"
#include "tw2_probe_init.h"
extern "C" __attribute__((visibility("default")))
const Tw2LocalPluginV1* tw2_get_local_plugin_v1() {
  static const Tw2LocalPluginV1 descriptor{1,sizeof(Tw2LocalPluginV1),
    "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0",
    &PPCImageConfig,&xstart};
  return &descriptor;
}
