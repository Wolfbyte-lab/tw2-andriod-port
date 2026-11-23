// Synthetic XEX bytes only. No copyrighted game data or guest execution.
#include "xex_loader.h"
#include "tw2_vfs.h"
#include <cassert>
#include <cstdarg>
#include <fstream>
#include <string>
#include <vector>

namespace {
int hle_calls = 0, boot_calls = 0;
VfsStats vfs;
void be32(std::vector<unsigned char>& b, size_t p, unsigned v) {
    b[p] = v >> 24; b[p+1] = v >> 16; b[p+2] = v >> 8; b[p+3] = v;
}
void le32(std::vector<unsigned char>& b, size_t p, unsigned v) {
    b[p] = v; b[p+1] = v >> 8; b[p+2] = v >> 16; b[p+3] = v >> 24;
}
void save(const char* path, const std::vector<unsigned char>& b) {
    std::ofstream f(path, std::ios::binary); f.write(reinterpret_cast<const char*>(b.data()), b.size());
    assert(f.good());
}
}
int __android_log_print(int, const char*, const char*, ...) { return 0; }
bool Tw2Vfs::MountDiscRoot(const std::string&) { return false; }
const VfsStats& Tw2Vfs::GetStats() { return vfs; }
extern "C" void HLE_InitRuntimeSubsystem() { ++hle_calls; }
extern "C" void TW2_Recomp_BootEntry() { ++boot_calls; }
int main(int argc, char** argv) {
    assert(argc == 2);
    std::vector<unsigned char> b(0x200, 0);
    b[0]='X'; b[1]='E'; b[2]='X'; b[3]='2';
    be32(b,8,0x100); be32(b,16,0x60); be32(b,20,2);
    be32(b,24,0x10201); be32(b,28,0x82000000);
    be32(b,32,0x3ff); be32(b,36,0x80);
    be32(b,0x64,0x100); be32(b,0x80,16);
    be32(b,0x88,0x100);
    // Unsupported compression must not set loaded or invoke runtime hooks.
    b[0x87]=2; save(argv[1],b);
    auto info=XexLoader::ParseAndMapXex(argv[1]);
    assert(!info.loaded && !info.image_unpacked && !info.error_msg.empty());
    assert(!XexLoader::GetLastXexInfo().loaded);
    assert(hle_calls==0 && boot_calls==0);
    // A basic-compression payload that is not a PE image also fails closed.
    b[0x87]=1; save(argv[1],b);
    info=XexLoader::ParseAndMapXex(argv[1]);
    assert(!info.loaded && !info.image_unpacked);
    assert(hle_calls==0 && boot_calls==0);
    // Correcting the same file permits a fresh load attempt.
    b[0x100]='M'; b[0x101]='Z'; le32(b,0x13c,0x40);
    b[0x140]='P'; b[0x141]='E'; b[0x146]=1;
    b[0x158]='.'; b[0x159]='t';
    save(argv[1],b);
    info=XexLoader::ParseAndMapXex(argv[1]);
    assert(info.loaded && info.image_unpacked && info.error_msg.empty());
    assert(hle_calls==1 && boot_calls==1);
}
