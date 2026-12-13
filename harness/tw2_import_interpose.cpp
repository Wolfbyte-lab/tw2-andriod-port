// tw2de (2026-12-13): does the guest's import call bind to the executable, or to the SDK?
//
// The harness links the SDK as a shared library, and when the log showed the SDK's own
// "STUB" line for an import the port had repointed, two explanations were left: the guest
// dispatches through the generated table (which the port repoints) or it calls the SDK
// symbol directly (which the table cannot reach). Defining the symbol here answers that in
// one run: if this line appears, the call binds to the executable and the harness can test
// import behaviour without a static SDK; if it does not, the call goes somewhere else and
// the static build is the only way in.
//
// This is an instrument, not the fix: the port's own answer lives in
// src/tw2_import_overrides.cpp.

#include <cstdint>
#include <sys/syscall.h>
#include <unistd.h>

#include <dlfcn.h>

#include <rex/ppc/context.h>

#include "tw2_log.h"

extern "C" void __imp__NetDll_getsockname(PPCContext& ctx, uint8_t* base) {
  (void)base;
  static int calls = 0;
  ++calls;
  if (calls <= 4) {
    TW2_LOG(ANDROID_LOG_INFO, "Witcher2Interpose",
            "[interpose] NetDll_getsockname reached the executable (call %d); returning WSAENOTSOCK",
            calls);
  }
  ctx.r3.u64 = 10038u;  // WSAENOTSOCK
}

// tw2de (2026-12-13): watch a kernel handle lookup answer.
//
// The guest dies in sub_82F776D0 dereferencing a null object, and the chain into it passes
// through sub_82880A60, whose whole body is ObReferenceObjectByHandle: look up an object by
// handle, and if the lookup succeeded, use the object. If the port answers "success" and
// leaves the out pointer alone, the guest uses a null - the same shape as the socket stub
// that lied. This wraps the SDK's function, logs the handle, the type, the out pointer, the
// status and the object the SDK actually wrote, then hands control back. It changes nothing.
using Tw2ImportFunc = void (*)(PPCContext&, uint8_t*);

static Tw2ImportFunc RealObReference() {
  static Tw2ImportFunc real = reinterpret_cast<Tw2ImportFunc>(
      dlsym(RTLD_NEXT, "__imp__ObReferenceObjectByHandle"));
  return real;
}

extern "C" void TW2_RegisterThreadContext(PPCContext& ctx);

extern "C" void __imp__ObReferenceObjectByHandle(PPCContext& ctx, uint8_t* base) {
  // The fault handler needs this thread's own context, and a guest thread that enters no probe is only seen here.
  TW2_RegisterThreadContext(ctx);
  const uint32_t handle = static_cast<uint32_t>(ctx.r3.u64);
  const uint32_t type = static_cast<uint32_t>(ctx.r4.u64);
  const uint32_t out_ptr = static_cast<uint32_t>(ctx.r5.u64);
  Tw2ImportFunc real = RealObReference();
  if (real == nullptr) {
    TW2_LOG(ANDROID_LOG_ERROR, "Witcher2Interpose",
            "[obref] no SDK implementation behind the interposer");
    ctx.r3.u64 = 0xC000000Du;  // STATUS_INVALID_PARAMETER, rather than a false success
    return;
  }
  real(ctx, base);
  const uint32_t status = static_cast<uint32_t>(ctx.r3.u64);
  uint32_t written = 0xDEADBEEF;
  if (base != nullptr && out_ptr >= 0x1000u) {
    const uint8_t* p = base + out_ptr;
    written = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
  }
  // tw2de (2026-12-13): the object the handle resolves to, and its first words. The stream that dies wraps an
  // empty block whose data came from a query that reads field +4 of the object behind this handle, so whether
  // that field is zero is the difference between a file that is open and one that is not.
  uint32_t object_words[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  if (base != nullptr && written >= 0x1000u) {
    for (int i = 0; i < 4; ++i) {
      const uint8_t* q = base + written + static_cast<uint32_t>(i) * 4u;
      object_words[i] = (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | uint32_t(q[3]);
    }
  }
  static int calls = 0;
  if (++calls <= 12) {
    // The tid, so this line can be matched against the thread that faults: the guest runs
    // several threads, and a call logged here on one of them says nothing about another.
    TW2_LOG(ANDROID_LOG_INFO, "Witcher2Interpose",
            "[obref] tid=%ld handle=0x%08X type=0x%08X out=0x%08X status=0x%08X object=0x%08X "
            "object[+0]=0x%08X [+4]=0x%08X [+8]=0x%08X [+12]=0x%08X",
            static_cast<long>(::syscall(SYS_gettid)), handle, type, out_ptr, status, written, object_words[0],
            object_words[1], object_words[2], object_words[3]);
  }
}
