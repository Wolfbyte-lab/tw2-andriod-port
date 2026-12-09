// tw2de (2026-12-09): kernel imports that the linked SDK archive stubs out, implemented here instead.
//
// The shipped build does not run src/tw2_hle_runtime.cpp's kernel stand-in. The generated code calls the
// SDK's own __imp__* functions through the guest function table in generated_src/tw2_android_init.cpp, and
// the archive the APK links (renut_thirdparty/lib/librexruntime.a) answers 44 of the game's 230 kernel
// imports with a stub: 17 return 0, 16 return a fixed constant, 4 have empty bodies, 4 log and return, and
// 3 have one stubbed branch. tools/patches/tw2_import_overrides.py repoints the table entries of the ones
// implemented here at the functions below, so the fix lives in this repo instead of in a rebuilt archive.
//
// The ABI is the SDK's own: void(PPCContext&, uint8_t*), guest memory at base + guest address, arguments in
// r3..r10, result in r3. A function here must leave r3 with what the guest expects, because the stub it
// replaces did.

#include <cstddef>
#include <cstdint>

#include <android/log.h>

#include <rex/ppc/context.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2Imp"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

// The guest keeps strings in its own address space at base + address; the image starts well above zero,
// so anything below 4 KiB is a null or garbage pointer rather than a string.
const char* GuestString(uint8_t* base, uint32_t addr) {
    if (!base || addr < 0x1000u) return nullptr;
    return reinterpret_cast<const char*>(base + addr);
}

}  // namespace

// xboxkrnl 0x0003 DbgPrint(const char* format, ...). The SDK stub logs only the call. The format is not
// interpreted (that needs the guest's varargs and the Xbox printf dialect); the literal text the title
// passes is logged, bounded, which is what a debug print is for.
extern "C" void Tw2OvrDbgPrint(PPCContext& ctx, uint8_t* base) {
    const char* text = GuestString(base, static_cast<uint32_t>(ctx.r3.u64));
    if (!text) return;
    char buf[256];
    size_t n = 0;
    while (n + 1 < sizeof(buf) && text[n] != '\0') {
        buf[n] = text[n];
        ++n;
    }
    buf[n] = '\0';
    if (n > 0) LOGI("[guest DbgPrint] %s", buf);
}

// xboxkrnl 0x0149 RtlUpcaseUnicodeChar(WCHAR ch) -> WCHAR. The SDK stub returns 0, which turns every
// upcased character the title compares or hashes into a null: a real uppercase mapping is the fix.
// Simple (one code unit to one code unit) mapping only, which is what this API is: Latin-1 and the micro
// sign; anything else is returned unchanged, as the console does for characters it has no mapping for.
extern "C" void Tw2OvrRtlUpcaseUnicodeChar(PPCContext& ctx, uint8_t* base) {
    (void)base;
    uint32_t ch = static_cast<uint32_t>(ctx.r3.u64) & 0xFFFFu;
    if (ch >= 'a' && ch <= 'z') {
        ch -= 0x20u;
    } else if (ch >= 0x00E0u && ch <= 0x00FEu && ch != 0x00F7u) {
        ch -= 0x20u;
    } else if (ch == 0x00B5u) {
        ch = 0x039Cu;  // micro sign -> Greek capital mu
    } else if (ch >= 0x0100u && ch <= 0x017Fu && (ch & 1u) == 0u) {
        ch -= 1u;  // Latin Extended-A: even code points are the uppercase forms
    }
    ctx.r3.u64 = ch;
}
