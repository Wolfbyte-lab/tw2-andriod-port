#include <cassert>
#include <cmath>
#include <string>
#include <jni.h>
#include "xex_loader.h"
#include "ppc_runtime.h"
#include "tw2_vfs.h"
#include "vk_renderer.h"
#include "xenos_gpu.h"

extern "C" void Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(JNIEnv*, jobject, jobject);
extern "C" void Java_com_port_witcher2_MainActivity_nativeUpdateInput(JNIEnv*, jobject, jint, jfloat, jfloat, jfloat, jfloat, jfloat, jfloat);
extern "C" void Java_com_port_witcher2_MainActivity_nativeOnSurfaceDestroyed(JNIEnv*, jobject);
namespace {
 XexInfo info;
 XexInfo parsed;
 bool mapped=true;
 int starts=0, inits=0;
 float trigger_l=-1, trigger_r=-1;
 ANativeWindow window;
 VfsStats vfs;
}
const XexInfo& XexLoader::GetLastXexInfo() { return info; }
XexInfo XexLoader::ParseAndMapXex(const std::string& path) { assert(path.empty()); return parsed; }
bool XexLoader::IsGuestMemoryMapped() { return mapped; }
uint8_t* XexLoader::GetGuestMemoryBase() { static uint8_t byte; return &byte; }
bool PpcRuntime::Initialize(uint8_t*, uint32_t) { ++inits; return true; }
void PpcRuntime::StartMainGuestThread() { ++starts; }
PpcRuntimeStats PpcRuntime::GetStats() { PpcRuntimeStats s{}; s.stage_name="TEST"; return s; }
const VfsStats& Tw2Vfs::GetStats() { return vfs; }
void VkRenderer::AttachWindow(ANativeWindow*) {}
void VkRenderer::DetachWindow() {}
std::string VkRenderer::GetGpuName() { return "TEST"; }
bool VkRenderer::IsSwapchainActive() { return false; }
int VkRenderer::GetCurrentFps() { return 0; }
XenosGpuStats XenosGpu::GetStats() { return {}; }
void ANativeWindow_release(ANativeWindow*) {}
ANativeWindow* ANativeWindow_fromSurface(JNIEnv*, jobject) { return &window; }
extern "C" void HLE_SetControllerState(uint16_t b, float lx, float ly, float rx, float ry, float lt, float rt) {
 assert(b==0x1000); assert(lx==0.1f && ly==-0.2f && rx==0.3f && ry==-0.4f);
 trigger_l=lt; trigger_r=rt;
}
int main() {
 JNIEnv env;
 // A missing/invalid executable must not boot.
 Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(&env,nullptr,nullptr);
 assert(starts==0 && inits==0);
 // A header-only image is not executable even if the loader marks it loaded.
 parsed.loaded=true; parsed.image_unpacked=false;
 Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(&env,nullptr,nullptr);
 assert(starts==0 && inits==0);
 // Valid content with no mapped memory must not boot either.
 parsed.image_unpacked=true; mapped=false;
 Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(&env,nullptr,nullptr);
 assert(starts==0 && inits==0);
 // A fully loaded, unpacked, mapped image starts the guest once.
 mapped=true;
 Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(&env,nullptr,nullptr);
 assert(starts==1 && inits==1);
 // When loader state says it was already loaded, surface recreation must not restart it.
 info=parsed;
 Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(&env,nullptr,nullptr);
 assert(starts==1 && inits==1);
 Java_com_port_witcher2_MainActivity_nativeUpdateInput(&env,nullptr,0x1000,0.1f,-0.2f,0.3f,-0.4f,0.6f,0.8f);
 assert(trigger_l==0.6f && trigger_r==0.8f);
 Java_com_port_witcher2_MainActivity_nativeOnSurfaceDestroyed(&env,nullptr);
}
