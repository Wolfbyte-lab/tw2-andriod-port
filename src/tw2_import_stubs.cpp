// tw2de (2026-12-15): the kernel import stubs, answered where the guest reaches them through a pointer.
//
// Every direct call to a kernel import in this title is compiled as `bl 0x833BF0xx`, and the codegen turns that into a
// plain C++ call of the SDK's __imp__ function, so the stub address never runs. A call that goes through a vtable or a
// stored pointer does not: it arrives at the address itself, the generated function table has no entry there (the
// tree's own registration is `{ 0x82D78B78, sub_82D78B78 }` style, functions only), and the call lands in the miss
// resolver and then in the uncompiled-call interpreter, which reads the thunk's bytes (0x01010125, primary opcode 0)
// and gives up. The guest is then told r3 = 0, which for a kernel call reads as success, and the work the import was
// supposed to do never happens.
//
// The 20:0x run shows exactly that for RtlEnterCriticalSection at 0x833BF0D4: one give-up, repeating for the whole
// run, on the critical section a loading path takes before it will go on. Registering that address with the runtime's
// function dispatcher did not help and could not: the miss resolver in src/tw2_indirect_guard.cpp answers from the
// port's own table on purpose, because the dispatcher's lookup takes a recursive mutex another guest thread was
// holding for a whole run. So the answer lives here, in the table the resolver and the interpreter both already read.
//
// The addresses are the stub addresses the generated tree calls (`// bl 0x833bf0d4` immediately above the
// `__imp__RtlEnterCriticalSection(ctx, base)` it emits), not addresses of this port's choosing.

#include <atomic>
#include <cstdint>

#include <android/log.h>

#include <rex/ppc/context.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2ImpStub"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

extern "C" {
void __imp__RtlInitializeCriticalSection(PPCContext& ctx, uint8_t* base);
void __imp__RtlEnterCriticalSection(PPCContext& ctx, uint8_t* base);
void __imp__RtlLeaveCriticalSection(PPCContext& ctx, uint8_t* base);
void __imp__KeQueryPerformanceFrequency(PPCContext& ctx, uint8_t* base);
void __imp__KeWaitForSingleObject(PPCContext& ctx, uint8_t* base);
void __imp__ExCreateThread(PPCContext& ctx, uint8_t* base);
}

namespace {

using ImportFn = void (*)(PPCContext&, uint8_t*);

struct ImportStub {
  uint32_t address;
  ImportFn fn;
  const char* name;
};

// Ordered by address, which is the order the tree's import table is laid out in.
const ImportStub kImportStubs[] = {
    {0x833BF0C4u, &__imp__RtlInitializeCriticalSection, "RtlInitializeCriticalSection"},
    {0x833BF0D4u, &__imp__RtlEnterCriticalSection, "RtlEnterCriticalSection"},
    {0x833BF0E4u, &__imp__RtlLeaveCriticalSection, "RtlLeaveCriticalSection"},
    {0x833BF324u, &__imp__KeQueryPerformanceFrequency, "KeQueryPerformanceFrequency"},
    {0x833BF624u, &__imp__KeWaitForSingleObject, "KeWaitForSingleObject"},
    {0x833BF6A4u, &__imp__ExCreateThread, "ExCreateThread"},
};

// work819: answered from any guest thread (resolver + interpreter);
// a plain ++ was a data race and lost counts.
std::atomic<uint64_t> g_answered{0};

}  // namespace

// The resolver and the interpreter both ask this before they interpret anything. Returning the real import here is the
// whole fix: the call runs, and the guest gets what the kernel would have given it.
extern "C" ImportFn Tw2ImportStubFor(uint32_t address) {
  for (const ImportStub& stub : kImportStubs) {
    if (stub.address == address) {
      const uint64_t answered = g_answered.fetch_add(1, std::memory_order_relaxed) + 1;
      if (answered <= 8) {
        LOGI("import stub 0x%08X (%s): answered with the real import, call %llu", address, stub.name,
             static_cast<unsigned long long>(answered));
      }
      return stub.fn;
    }
  }
  return nullptr;
}

// work973: classification only, for census branch-dest counting in the
// interpreter. No answered count, no log: asking whether an address is a
// stub is not answering a call through it.
extern "C" ImportFn Tw2ImportStubPeekFor(uint32_t address) {
  for (const ImportStub& stub : kImportStubs) {
    if (stub.address == address) {
      return stub.fn;
    }
  }
  return nullptr;
}

extern "C" const char* Tw2ImportStubName(uint32_t address) {
  for (const ImportStub& stub : kImportStubs) {
    if (stub.address == address) {
      return stub.name;
    }
  }
  return nullptr;
}

extern "C" int Tw2ImportStubCount() { return static_cast<int>(sizeof(kImportStubs) / sizeof(kImportStubs[0])); }
