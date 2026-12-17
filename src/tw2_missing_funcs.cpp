// tw2de (2026-12-10, v83): dispatch the one vtable method the recompiler never emitted.
//
// The stream/text object the boot path builds (v81 and v82 logs: r3 0x44A6F1E0, vtable 0x82291EC8) has a
// stream interface in slots 1..4 of its table. Slots 1, 2 and 4 point at recompiled functions
// (0x82F716E0, 0x82F71698, 0x82F71660). Slot 3 points at 0x82F71680, and that address is real code in
// the image but has no recompiled function at all:
//
//     0x82F71680  lwz r3,12(r3)     ; the stream this one wraps
//     0x82F71684  lwz r11,0(r3)     ; its vtable
//     0x82F71688  lwz r10,12(r11)   ; its Size
//     0x82F7168C  mtctr r10
//     0x82F71690  bctr              ; tail call: no frame, lr untouched
//
// Verified rather than assumed: every other target in that table has a DEFINE_REX_FUNC in generated_src,
// and 0x82F71680 has none (the recompiler only emits functions from the XEX function table, and this one
// is referenced only from a vtable). An indirect call to an address with no dispatch entry lands in
// rex::runtime::InvalidFunctionTrap, whose only way out is REX_FATAL -> std::abort.
//
// What the v82 log shows instead: the main guest thread stops with lr on the return address of exactly
// that call (0x82F88EE0, the bctrl at 0x82F88EDC), r3 still the object, r1 unchanged, for 800 samples,
// burning a core, with no fatal line in the file and no kernel call. So the call never comes back and the
// trap never reaches the log. Registering the method natively gives that call somewhere to go, and the
// first call is logged so the next run says plainly whether this was the stuck call.

#include <cstdint>
#include <cstdio>

#include <android/log.h>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>

#include "tw2_log.h"

#define LOG_TAG "Witcher2Missing"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// tw2de (2026-12-11, v99): this thread's kernel id, so a thread named in another log line can be matched to ours.
extern "C" int TW2_SelfTid();

namespace {

// The stream slice's Size, 0x82F71680. Guest memory is big-endian: read words with the bytes swapped,
// never with a memcpy (the same mistake that made v81's sampler print byte-reversed addresses).
uint32_t GuestWord(const uint8_t* base, uint32_t addr) {
  if (base == nullptr || addr < 0x1000u) {
    return 0;
  }
  const uint8_t* p = base + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

constexpr uint32_t kSliceSizeAddress = 0x82F71680u;
// tw2de (2026-12-10, v87): the second one. The slice's Size forwards to the stream it wraps, and that stream's Size is
// 0x82472828, which sits 8 bytes into sub_82472820 and is not a function start either. v84 registered only the first
// of the two, so the guest's own tail call from the slice still landed on an unregistered address.
//
//     0x82472820  lwz r3,28(r3)     ; the object the stream holds
//     0x82472824  b 0x828D0E18       ; tail call
//     0x828D0E18  lwz r3,44(r3)     ; its size
//     0x828D0E1C  blr
constexpr uint32_t kInnerSizeAddress = 0x82472828u;

// tw2de (2026-12-11, v91): the lock-free answer, defined at the bottom of this file. Declared here because the stream
// Size below asks it for the inner method, and it must not ask the dispatcher: the v90 log puts the guest main thread
// inside that call, blocked on the dispatcher's recursive mutex.
extern "C" ::PPCFunc* TW2_MissingFunctionFor(uint32_t address);
extern "C" void* TW2_FunctionDispatcher();  // src/rex_boot.cpp

// tw2de (2026-12-15): the import stub table, defined in src/tw2_import_stubs.cpp.
extern "C" ::PPCFunc* Tw2ImportStubFor(uint32_t address);

uint64_t g_calls = 0;
uint64_t g_unresolved = 0;
uint64_t g_inner_calls = 0;
uint64_t g_bad_inner = 0;

// Faithful translation of the five instructions above, with the same tail-call semantics: ctx.lr is left
// alone, so the caller returns to its own return address exactly as it would have.
void Tw2SliceSize(PPCContext& ctx, uint8_t* base) {
  const uint32_t object = static_cast<uint32_t>(ctx.r3.u32);
  const uint32_t inner = GuestWord(base, object + 12);
  const uint32_t vtable = GuestWord(base, inner);
  const uint32_t target = GuestWord(base, vtable + 12);
  if (++g_calls <= 4) {
    LOGI("stream Size at 0x82F71680: object 0x%08X inner 0x%08X inner vtable 0x%08X -> 0x%08X",
         object, inner, vtable, target);
  }
  ctx.r3.u64 = static_cast<uint64_t>(inner);
  // tw2de (2026-12-11, v91): the whole stall, in one line. The v90 log resolves the guest main thread's host stack as
  // Tw2SliceSize (this file, line 83) -> FunctionDispatcher::GetFunction -> recursive_mutex::lock, waiting in futex for
  // the whole run. This function is the one this port registered to answer 0x82F71680, and it answered by taking the
  // dispatcher's lock. It now answers from the same lock-free table the miss resolver uses, so the guest never waits
  // on a lock this port can see.
  ::PPCFunc* fn = TW2_MissingFunctionFor(target);
  if (fn == nullptr) {
    // Nothing to call: answer 0 rather than walk into the runtime's trap, which aborts the process.
    if (++g_unresolved <= 4) {
      LOGI("stream Size at 0x82F71680: inner Size 0x%08X is not a recompiled function; answered 0", target);
    }
    ctx.r3.u64 = 0;
    return;
  }
  fn(ctx, base);
}

// tw2de (2026-12-17): the length of the files this thread opened, newest last. The stream open (sub_82F89570) records
// it; the inner Size below answers from it when the guest's own length word is zero, which is what made the loader grow
// a buffer instead of allocating once (texture.cache is 738 MB and the RSS went +1045 MB, +1053 MB).
struct OpenLengths {
  unsigned long long v[4];
  unsigned n;
};
thread_local OpenLengths t_open_lengths{};

extern "C" void Tw2NoteOpenLength(const char* /*path*/, unsigned long long length) {
  if (length == 0)
    return;
  t_open_lengths.v[t_open_lengths.n & 3u] = length;
  ++t_open_lengths.n;
}

static unsigned long long LastOpenLength() {
  return t_open_lengths.n == 0 ? 0ull : t_open_lengths.v[(t_open_lengths.n - 1u) & 3u];
}

// The inner stream's Size, 0x82472828: two guest loads, nothing else.
void Tw2InnerSize(PPCContext& ctx, uint8_t* base) {
  const uint32_t object = static_cast<uint32_t>(ctx.r3.u32);
  const uint32_t inner = GuestWord(base, object + 28);
  // The guest would read wherever these words point; here a bad one would fault the port, so a word outside the
  // guest arena is answered as zero and said out loud instead.
  uint32_t size = 0;
  if (inner >= 0x1000u && inner < 0xF0000000u) {
    size = GuestWord(base, inner + 44);
  } else if (++g_bad_inner <= 4) {
    LOGI("stream inner Size at 0x82472828: object 0x%08X holds 0x%08X at +28, which is not a guest address; answered 0",
         object, inner);
  }
  // tw2de (2026-12-17): the guest's length word is zero, so answer the file this thread opened last - and write it,
  // but only into something that is really an object: a guest heap address, aligned, whose first word is a vtable
  // inside the image. 0x003A005C fails all three, which is what the open used to write to.
  if (size == 0 && inner >= 0x40000000u && inner < 0x80000000u && (inner & 3u) == 0u) {
    const uint32_t vtable = GuestWord(base, inner);
    const unsigned long long last = LastOpenLength();
    if (last != 0 && vtable >= 0x82000000u && vtable < 0x84000000u) {
      uint8_t* p = base + inner + 44;
      p[0] = uint8_t(last >> 24);
      p[1] = uint8_t(last >> 16);
      p[2] = uint8_t(last >> 8);
      p[3] = uint8_t(last);
      size = static_cast<uint32_t>(last);
      static unsigned filled = 0;
      if (++filled <= 8) {
        LOGI("stream inner Size at 0x82472828: object 0x%08X inner 0x%08X answered %u bytes from the last open (vtable "
             "0x%08X)",
             object, inner, size, vtable);
      }
    }
  }
  if (++g_inner_calls <= 4) {
    LOGI("stream inner Size at 0x82472828: object 0x%08X inner 0x%08X -> size 0x%08X (%u)", object, inner, size,
         size);
  }
  ctx.r3.u64 = size;
}

}  // namespace

// tw2de (2026-12-11, v89): the lock-free answer the indirect miss resolver asks for before it touches the dispatcher.
// Both of these are already registered in the dispatcher below; this only makes them reachable without the mutex.
extern "C" ::PPCFunc* TW2_MissingFunctionFor(uint32_t address) {
  // tw2de (2026-12-15): a kernel import stub reached through a pointer is an import, not guest code. See
  // src/tw2_import_stubs.cpp for why the address needs an answer here rather than in the dispatcher.
  if (::PPCFunc* import = Tw2ImportStubFor(address)) {
    return import;
  }
  if (address == kSliceSizeAddress) {
    return &Tw2SliceSize;
  }
  if (address == kInnerSizeAddress) {
    return &Tw2InnerSize;
  }
  return nullptr;
}

// Called from src/rex_boot.cpp once the runtime is set up and before the module is launched, so the entry
// exists before the guest can make the call.
extern "C" void TW2_RegisterMissingFunctions() {
  LOGI("missing functions: running on thread id %d", TW2_SelfTid());
  // tw2de (2026-12-16): through src/rex_boot.cpp, whose rex::Runtime layout is the runtime library's. Read here, the
  // inline accessor returned a different member of the Runtime, so these two registrations went to an object that was
  // not the dispatcher (which is why the lock-free answers below are what the guest actually reached).
  auto* dispatcher = static_cast<rex::runtime::FunctionDispatcher*>(TW2_FunctionDispatcher());
  if (dispatcher == nullptr) {
    LOGI("missing functions: no function dispatcher yet; 0x82F71680 stays unregistered");
    return;
  }
  const bool ok = dispatcher->SetFunction(kSliceSizeAddress, &Tw2SliceSize);
  LOGI("missing functions: registered 0x%08X (stream Size) natively: %s", kSliceSizeAddress, ok ? "ok" : "REFUSED");
  const bool ok_inner = dispatcher->SetFunction(kInnerSizeAddress, &Tw2InnerSize);
  LOGI("missing functions: registered 0x%08X (inner stream Size) natively: %s", kInnerSizeAddress,
       ok_inner ? "ok" : "REFUSED");
}
