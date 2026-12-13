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
