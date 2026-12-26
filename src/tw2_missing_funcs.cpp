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
#include <atomic>
#include <chrono>  // 595: entry-probe throttle
#include <cstdio>
#include <cstring>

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

// tw2de (2026-12-17): the guest's own Size, read faithfully. 0x82472828 is two instructions:
//
//     0x82472828  lwz r3, 0x1c(r3)   ; the object this stream wraps
//     0x8247282C  b   0x828D0E20      ; and 0x828D0E20 is: lwz r3, 0x18(r3); blr
//
// so the length the guest asks for is the word at +0x18 of that wrapped object. This answered from +44 (0x2c) until
// now, which is a different field: in the append at 0x828D0E68, +0x2c is the write position, advanced after every
// copy. That is why the guest was told zero for game:\data\texture.cache (738 MB) and its loader grew a buffer
// instead of allocating once. The per-thread table of open lengths and the write into +0x2c are gone with it: the
// object the guest hands us already holds the answer, and writing into a live stream object was never ours to do.
void Tw2InnerSize(PPCContext& ctx, uint8_t* base) {
  const uint32_t object = static_cast<uint32_t>(ctx.r3.u32);
  const uint32_t inner = GuestWord(base, object + 28);
  // The guest would read wherever these words point; here a bad one would fault the port, so a word outside the
  // guest arena is answered as zero and said out loud instead.
  uint32_t size = 0;
  uint32_t write_pos = 0;
  if (inner >= 0x1000u && inner < 0xF0000000u) {
    size = GuestWord(base, inner + 24);      // +0x18: what the guest's own Size returns
    write_pos = GuestWord(base, inner + 44); // +0x2c: the field this used to answer from, kept in the log only
  } else if (++g_bad_inner <= 4) {
    LOGI("stream inner Size at 0x82472828: object 0x%08X holds 0x%08X at +28, which is not a guest address; answered 0",
         object, inner);
  }
  if (++g_inner_calls <= 16) {
    LOGI("stream inner Size at 0x82472828: object 0x%08X inner 0x%08X answered %u bytes (+0x18 %u, +0x2c %u)", object,
         inner, size, size, write_pos);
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


// tw2de (2026-12-18): the probe that settles where the renderer object's +0x37c comes from.
//
// The renderer's init at 0x828A4248 fills +0x37c in one of two ways: it takes the parent's +0x14 if that is
// non-null, and otherwise it asks the video heap for 0x24 bytes at 0x828A4400 and builds a child in the block.
// The heap's allocator is slot 0x28 of vtable 0x820FC170, which is 0x829D6420. Whatever that returns is what
// gets stored at +0x37c, and the init returns 1 either way, so a zero answer is invisible until the state-1
// update at 0x828A33DC calls through the null pointer.
//
// This wraps that one allocator: it runs the real body unchanged, then records the requested size and the
// answer. It prints nothing itself; the boot heartbeat prints the line every five seconds. No locks, no
// allocation, no behaviour change.
constexpr uint32_t kVideoHeapAllocAddress = 0x829D6420u;

std::atomic<unsigned long long> g_ha_calls{0};
std::atomic<unsigned long long> g_ha_zero{0};
std::atomic<unsigned long long> g_ha_24{0};
std::atomic<unsigned long long> g_ha_24_zero{0};
std::atomic<unsigned long long> g_ha_390_zero{0};
std::atomic<uint32_t> g_ha_last_size{0};
std::atomic<uint32_t> g_ha_last_result{0};

using HaRecompFunc = void (*)(PPCContext*, uint8_t*);
extern "C" HaRecompFunc TW2_LookupRecompiledFunc(uint32_t guest_addr) __attribute__((weak));
HaRecompFunc g_ha_real = nullptr;

void Tw2HeapAlloc(PPCContext& ctx, uint8_t* base) {
  const uint32_t size = uint32_t(ctx.r4.u64);
  if (g_ha_real != nullptr) {
    g_ha_real(&ctx, base);
  }
  const uint32_t result = uint32_t(ctx.r3.u64);
  g_ha_calls.fetch_add(1, std::memory_order_relaxed);
  g_ha_last_size.store(size, std::memory_order_relaxed);
  g_ha_last_result.store(result, std::memory_order_relaxed);
  if (result == 0) {
    g_ha_zero.fetch_add(1, std::memory_order_relaxed);
    if (size == 0x24u) g_ha_24_zero.fetch_add(1, std::memory_order_relaxed);
    if (size == 0x390u) g_ha_390_zero.fetch_add(1, std::memory_order_relaxed);
  }
  if (size == 0x24u) g_ha_24.fetch_add(1, std::memory_order_relaxed);
}


// tw2de (2026-12-19): the arena the movie's USM header is parsed in, counted.
//
// The movie player builds one fixed arena for the whole header: at 0x828B3C84 it stores 0x2800 at manager+0xB84,
// allocates a 0x2800 buffer and wraps it in the object at manager+0xB80. Everything the header parse allocates comes
// out of that 10 KB through the first-fit heap at 0x828A1E08, whose two public doors are the virtual methods the
// arena object carries: 0x828A25F0 (allocate) and 0x828A26E0 (destroy the object / release).
//
// The 22:08 run shows the second header section's 96-byte request answered 0, and a null object reaching the
// disposer as a result. Two readings fit that and they need different fixes: the section legitimately needs more
// than 10 KB (then this movie cannot load anywhere and the game must be made to skip it), or the parse leaks its
// transient blocks because a free never lands (then the arena fills long before it should). Calls against releases,
// and the bytes asked for before the first refusal, separate them. This changes no behaviour: the real body runs and
// the answer is recorded after it.
constexpr uint32_t kArenaAllocAddress = 0x828A25F0u;
constexpr uint32_t kArenaReleaseAddress = 0x828A26E0u;

std::atomic<unsigned long long> g_aa_calls{0};
std::atomic<unsigned long long> g_aa_bytes{0};
std::atomic<unsigned long long> g_aa_zero{0};
std::atomic<unsigned long long> g_ar_calls{0};
std::atomic<uint32_t> g_aa_last_size{0};
std::atomic<uint32_t> g_aa_last_object{0};
HaRecompFunc g_aa_real = nullptr;
HaRecompFunc g_ar_real = nullptr;

extern "C" void TW2_SetArenaProbeOriginals(void* alloc_fn, void* release_fn) {
  g_aa_real = reinterpret_cast<HaRecompFunc>(alloc_fn);
  g_ar_real = reinterpret_cast<HaRecompFunc>(release_fn);
}

extern "C" void Tw2ArenaAllocProbe(PPCContext& ctx, uint8_t* base) {
  const uint32_t object = static_cast<uint32_t>(ctx.r3.u64);
  const uint32_t size = static_cast<uint32_t>(ctx.r4.u64);
  if (g_aa_real != nullptr) {
    g_aa_real(&ctx, base);
  }
  const uint32_t result = static_cast<uint32_t>(ctx.r3.u64);
  const unsigned long long calls = g_aa_calls.fetch_add(1, std::memory_order_relaxed) + 1;
  const unsigned long long bytes = g_aa_bytes.fetch_add(size, std::memory_order_relaxed) + size;
  g_aa_last_size.store(size, std::memory_order_relaxed);
  g_aa_last_object.store(object, std::memory_order_relaxed);
  if (result == 0) {
    const unsigned long long zero = g_aa_zero.fetch_add(1, std::memory_order_relaxed) + 1;
    if (zero <= 8 || zero % 64 == 0) {
      LOGI("arena alloc: REFUSED %u bytes (refusal %llu) after %llu calls / %llu bytes, %llu releases, arena 0x%08X "
           "head %08X %08X %08X %08X %08X %08X",
           size, zero, calls, bytes, g_ar_calls.load(std::memory_order_relaxed), object,
           GuestWord(base, object + 0), GuestWord(base, object + 4), GuestWord(base, object + 8),
           GuestWord(base, object + 12), GuestWord(base, object + 16), GuestWord(base, object + 20));
    }
    return;
  }
  if (calls <= 4 || calls % 128 == 0) {
    LOGI("arena alloc: call %llu size %u -> 0x%08X, %llu bytes and %llu releases so far", calls, size, result, bytes,
         g_ar_calls.load(std::memory_order_relaxed));
  }
}

extern "C" void Tw2ArenaReleaseProbe(PPCContext& ctx, uint8_t* base) {
  if (g_ar_real != nullptr) {
    g_ar_real(&ctx, base);
  }
  g_ar_calls.fetch_add(1, std::memory_order_relaxed);
}


// tw2de (2026-12-18): the second half of the probe. 0x828A4248 is the renderer init that fills +0x37c from the
// parent's +0x14, or builds a child from the video heap when that is empty. It returns 1 either way. This runs
// the real body unchanged and then reads the field, so the log says whether +0x37c was already empty the moment
// the init returned, which separates "the allocation failed" from "something cleared it later".
constexpr uint32_t kRendererInitAddress = 0x828A4248u;
std::atomic<unsigned long long> g_ri_calls{0};
std::atomic<unsigned long long> g_ri_null{0};
std::atomic<uint32_t> g_ri_last{0xFFFFFFFFu};
std::atomic<uint32_t> g_ri_last_parent14{0};
HaRecompFunc g_init_real = nullptr;

// tw2de (2026-12-18): the addresses the init was called on, so the state machine can be matched against them by
// address rather than by inference. A small ring is enough: the run builds a handful of these objects.
constexpr unsigned kInitSeenMax = 32u;
std::atomic<uint32_t> g_ri_seen[kInitSeenMax];
std::atomic<unsigned> g_ri_seen_count{0};
// tw2de (2026-12-18): the init makes virtual calls before it stores +0x37c (0x828A42B8, 0x828A42D0, 0x828A42F4,
// 0x828A4344), so a state-machine run re-entered from one of those would see the field still holding the
// constructor's zero. Two rings separate that from 'never initialised' and from 'cleared afterwards'.
std::atomic<uint32_t> g_ri_done[kInitSeenMax];
std::atomic<unsigned> g_ri_done_count{0};

static bool Tw2InRing(const std::atomic<uint32_t>* ring, std::atomic<unsigned>& count, uint32_t addr) {
  const unsigned n = count.load(std::memory_order_relaxed);
  const unsigned upto = n < kInitSeenMax ? n : kInitSeenMax;
  for (unsigned i = 0; i < upto; ++i) {
    if (ring[i].load(std::memory_order_relaxed) == addr) return true;
  }
  return false;
}

static bool Tw2InitSawAddress(uint32_t addr) { return Tw2InRing(g_ri_seen, g_ri_seen_count, addr); }

static bool Tw2InitFinishedOn(uint32_t addr) { return Tw2InRing(g_ri_done, g_ri_done_count, addr); }

void Tw2RendererInitProbe(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = uint32_t(ctx.r3.u64);
  const uint32_t parent = uint32_t(ctx.r4.u64);
  // recorded before the real body runs, so a re-entered state machine can tell that the init had started on it.
  {
    const unsigned slot = g_ri_seen_count.fetch_add(1, std::memory_order_relaxed) % kInitSeenMax;
    g_ri_seen[slot].store(self, std::memory_order_relaxed);
  }
  uint32_t parent14 = 0xFFFFFFFFu;
  if (parent != 0 && base != nullptr) {
    const uint8_t* p = base + parent + 0x14u;
    parent14 = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
  }
  if (g_init_real != nullptr) {
    g_init_real(&ctx, base);
  }
  uint32_t field = 0xFFFFFFFFu;
  if (self != 0 && base != nullptr) {
    const uint8_t* p = base + self + 0x37Cu;
    field = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
  }
  const unsigned long long seen = g_ri_calls.fetch_add(1, std::memory_order_relaxed);
  if (field == 0) g_ri_null.fetch_add(1, std::memory_order_relaxed);
  g_ri_last.store(field, std::memory_order_relaxed);
  g_ri_last_parent14.store(parent14, std::memory_order_relaxed);
  {
    const unsigned slot = g_ri_done_count.fetch_add(1, std::memory_order_relaxed) % kInitSeenMax;
    g_ri_done[slot].store(self, std::memory_order_relaxed);
  }
  // tw2de (2026-12-18): name the objects, not just the counts. The counters below were invisible for a whole run
  // because the report line is truncated, so the first few calls also go out as their own lines.
  if (seen < 4u) {
    LOGI("init probe: self=0x%08X parent=0x%08X parent+0x14=0x%08X -> +0x37c=0x%08X", self, parent, parent14, field);
  }
  // and a line whenever an init leaves the field empty, however many calls in, because that is the event itself.
  if (field == 0) {
    LOGI("init probe: LEFT +0x37c EMPTY on self=0x%08X parent=0x%08X parent+0x14=0x%08X", self, parent, parent14);
  }
}

// tw2de (2026-12-18): the state machine that runs on this object, 0x828A34F8, is vtable slot 13 of the class the
// constructor at 0x828A5080 builds (vtable 0x820EE7B8). Wrapping it names the object that reaches state 1 with an
// empty +0x37c, and the init probe above says whether that same address was ever initialised.
constexpr uint32_t kStateMachineAddress = 0x828A34F8u;
std::atomic<unsigned long long> g_sm_calls{0};
std::atomic<unsigned long long> g_sm_null37c{0};
std::atomic<uint32_t> g_sm_last{0xFFFFFFFFu};
HaRecompFunc g_sm_real = nullptr;

static uint32_t Tw2GuestWord(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

void Tw2StateMachineProbe(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = uint32_t(ctx.r3.u64);
  uint32_t state = 0xFFFFFFFFu;
  uint32_t field = 0xFFFFFFFFu;
  uint32_t link = 0xFFFFFFFFu;
  if (self >= 0x1000u && base != nullptr) {
    state = Tw2GuestWord(base, self + 4u);
    field = Tw2GuestWord(base, self + 0x37Cu);
    // +0x380 is what the constructor stored from the parent's +0xc, the one link back to the object the init took
    // as its second argument.
    link = Tw2GuestWord(base, self + 0x380u);
  }
  const bool init_saw = self >= 0x1000u && Tw2InitSawAddress(self);
  const bool init_done = self >= 0x1000u && Tw2InitFinishedOn(self);
  const unsigned long long seen = g_sm_calls.fetch_add(1, std::memory_order_relaxed);
  if (field == 0) g_sm_null37c.fetch_add(1, std::memory_order_relaxed);
  g_sm_last.store(field, std::memory_order_relaxed);
  if (seen < 6u) {
    LOGI("state machine probe: self=0x%08X state=%u +0x37c=0x%08X link+0x380=0x%08X init_started=%s init_finished=%s", self,
         state, field, link, init_saw ? "yes" : "no", init_done ? "yes" : "no");
  }
  if (g_sm_real != nullptr) {
    g_sm_real(&ctx, base);
  }
}

// tw2de (2026-12-18): 0x828A33B8, the state-1 handler that dereferences +0x37c. Its only direct caller is the
// state machine's bl at 0x828A3568, yet the null call at its bctrl happened in a run before the state machine had
// been called even once - so something reaches it through the dispatcher's table, which is exactly the path a
// SetFunction wrapper covers. Print this, the field and the return address, and the caller names itself.
constexpr uint32_t kStateHandlerAddress = 0x828A33B8u;
std::atomic<unsigned long long> g_sh_calls{0};
std::atomic<unsigned long long> g_sh_null37c{0};
HaRecompFunc g_sh_real = nullptr;

void Tw2StateHandlerProbe(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = uint32_t(ctx.r3.u64);
  const uint32_t ret = static_cast<uint32_t>(ctx.lr);
  uint32_t state = 0xFFFFFFFFu;
  uint32_t field = 0xFFFFFFFFu;
  if (self >= 0x1000u && base != nullptr) {
    state = Tw2GuestWord(base, self + 4u);
    field = Tw2GuestWord(base, self + 0x37Cu);
  }
  const bool init_done = self >= 0x1000u && Tw2InitFinishedOn(self);
  const unsigned long long seen = g_sh_calls.fetch_add(1, std::memory_order_relaxed);
  if (field == 0) g_sh_null37c.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("state handler probe: self=0x%08X state=%u +0x37c=0x%08X from lr=0x%08X init_finished=%s", self, state, field, ret,
         init_done ? "yes" : "no");
  }
  if (g_sh_real != nullptr) {
    g_sh_real(&ctx, base);
  }
}

extern "C" const char* TW2_HeapAllocReport() {
  // tw2de (2026-12-18): 300 bytes was too small for the allocator part plus the init suffix, so the suffix was
  // dropped on every line of the 02:29 and 03:40 runs. The guard below now leaves room for the whole thing.
  static char out[768];
  std::snprintf(out, sizeof(out),
                "video heap alloc 0x%08X: calls %llu, zero answers %llu | 0x24 requests %llu, of those zero %llu | "
                "0x390 zero %llu | last size 0x%X last answer 0x%08X",
                kVideoHeapAllocAddress, g_ha_calls.load(std::memory_order_relaxed),
                g_ha_zero.load(std::memory_order_relaxed), g_ha_24.load(std::memory_order_relaxed),
                g_ha_24_zero.load(std::memory_order_relaxed), g_ha_390_zero.load(std::memory_order_relaxed),
                g_ha_last_size.load(std::memory_order_relaxed), g_ha_last_result.load(std::memory_order_relaxed));
  const size_t used = std::strlen(out);
  if (used + 340u < sizeof(out)) {
    std::snprintf(out + used, sizeof(out) - used,
                  " || renderer init 0x%08X: calls %llu, left +0x37c null %llu | last +0x37c 0x%08X, parent +0x14 0x%08X",
                  kRendererInitAddress, g_ri_calls.load(std::memory_order_relaxed),
                  g_ri_null.load(std::memory_order_relaxed), g_ri_last.load(std::memory_order_relaxed),
                  g_ri_last_parent14.load(std::memory_order_relaxed));
  }
  const size_t used2 = std::strlen(out);
  if (used2 + 160u < sizeof(out)) {
    std::snprintf(out + used2, sizeof(out) - used2,
                  " || state machine 0x%08X: calls %llu, saw +0x37c null %llu | last +0x37c 0x%08X", kStateMachineAddress,
                  g_sm_calls.load(std::memory_order_relaxed), g_sm_null37c.load(std::memory_order_relaxed),
                  g_sm_last.load(std::memory_order_relaxed));
  }
  const size_t used3 = std::strlen(out);
  if (used3 + 140u < sizeof(out)) {
    std::snprintf(out + used3, sizeof(out) - used3,
                  " || state handler 0x%08X: calls %llu, saw +0x37c null %llu", kStateHandlerAddress,
                  g_sh_calls.load(std::memory_order_relaxed), g_sh_null37c.load(std::memory_order_relaxed));
  }
  return out;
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
  // tw2de (2026-12-18): the video heap allocator probe. The real body is looked up first, because SetFunction
  // replaces the entry; without it the wrapper would have nothing to call.
  // tw2de (2026-12-18, second probe): ask the module's own function table, not the port's indirect-call table.
  // TW2_LookupRecompiledFunc answers for indirect calls and returned null here for two functions that the
  // delivered library plainly contains (readelf: sub_829D6420 is a 356-byte FUNC, sub_828A4248 a 3988-byte FUNC),
  // which is why the first probe never installed.
  g_ha_real = reinterpret_cast<HaRecompFunc>(dispatcher->GetFunction(kVideoHeapAllocAddress));
  // tw2de (2026-12-18): only wrap the allocator when its real body is a recompiled function. If it is not - and
  // a vtable-only target often is not - registering here would replace the interpreter path with a wrapper that
  // has nothing to call, and the run would break in a new way. Leave it alone and say so.
  if (g_ha_real == nullptr) {
    LOGI("missing functions: 0x%08X (video heap Alloc) is not a recompiled function; NOT wrapped, the init probe "
         "below is the one to read", kVideoHeapAllocAddress);
  } else {
    const bool ok_alloc = dispatcher->SetFunction(kVideoHeapAllocAddress, &Tw2HeapAlloc);
    LOGI("missing functions: registered 0x%08X (video heap Alloc probe): %s", kVideoHeapAllocAddress,
         ok_alloc ? "ok" : "REFUSED");
  }
  g_init_real = reinterpret_cast<HaRecompFunc>(dispatcher->GetFunction(kRendererInitAddress));
  if (g_init_real != nullptr) {
    const bool ok_init = dispatcher->SetFunction(kRendererInitAddress, &Tw2RendererInitProbe);
    LOGI("missing functions: registered 0x%08X (renderer init probe): %s", kRendererInitAddress,
         ok_init ? "ok" : "REFUSED");
  } else {
    LOGI("missing functions: 0x%08X (renderer init) is not a recompiled function; NOT wrapped", kRendererInitAddress);
  }
  g_sm_real = reinterpret_cast<HaRecompFunc>(dispatcher->GetFunction(kStateMachineAddress));
  if (g_sm_real != nullptr) {
    const bool ok_sm = dispatcher->SetFunction(kStateMachineAddress, &Tw2StateMachineProbe);
    LOGI("missing functions: registered 0x%08X (state machine probe): %s", kStateMachineAddress, ok_sm ? "ok" : "REFUSED");
  } else {
    LOGI("missing functions: 0x%08X (state machine) is not a recompiled function; NOT wrapped", kStateMachineAddress);
  }
  g_sh_real = reinterpret_cast<HaRecompFunc>(dispatcher->GetFunction(kStateHandlerAddress));
  if (g_sh_real != nullptr) {
    const bool ok_sh = dispatcher->SetFunction(kStateHandlerAddress, &Tw2StateHandlerProbe);
    LOGI("missing functions: registered 0x%08X (state handler probe): %s", kStateHandlerAddress, ok_sh ? "ok" : "REFUSED");
  } else {
    LOGI("missing functions: 0x%08X (state handler) is not a recompiled function; NOT wrapped", kStateHandlerAddress);
  }
}

// tw2de (2026-12-18): entry probes, called from the generated body itself rather than from the dispatcher's table.
//
// The table wrappers above only see indirect calls: FunctionDispatcher::SetFunction replaces an entry the generated
// code consults for an indirect call, and a direct bl never goes near it. That is why the renderer-init probe read
// zero calls in the 12:00 run while the init had plainly run. These two are inserted at the top of the generated
// bodies by tools/patches/tw2_entry_probes.py, so every caller is counted: direct bl, indirect, and any interpreted
// walk alike. __builtin_return_address(0) is the host caller, which addr2line names against the shipped library.
constexpr uint32_t kStateHandlerEntryAddress = 0x828A33B8u;
constexpr uint32_t kRendererInitEntryAddress = 0x828A4248u;
std::atomic<unsigned long long> g_ent_sh_calls{0};
std::atomic<unsigned long long> g_ent_sh_null{0};
std::atomic<unsigned long long> g_ent_ri_calls{0};

extern "C" void TW2_EntryProbe_StateHandler(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = static_cast<uint32_t>(ctx.r3.u64);
  const unsigned long long seen = g_ent_sh_calls.fetch_add(1, std::memory_order_relaxed);
  uint32_t state = 0xFFFFFFFFu;
  uint32_t field = 0xFFFFFFFFu;
  if (self >= 0x1000u && base != nullptr) {
    state = Tw2GuestWord(base, self + 4u);
    field = Tw2GuestWord(base, self + 0x37Cu);
  }
  if (field == 0) g_ent_sh_null.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("entry probe 0x%08X: call %llu self=0x%08X state=%u +0x37c=0x%08X lr=0x%08X host_caller=%p",
         kStateHandlerEntryAddress, seen, self, state, field, static_cast<uint32_t>(ctx.lr),
         __builtin_return_address(0));
  }
}

extern "C" void TW2_EntryProbe_RendererInit(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = static_cast<uint32_t>(ctx.r3.u64);
  const uint32_t parent = static_cast<uint32_t>(ctx.r4.u64);
  const unsigned long long seen = g_ent_ri_calls.fetch_add(1, std::memory_order_relaxed);
  uint32_t parent14 = 0xFFFFFFFFu;
  if (parent >= 0x1000u && base != nullptr) parent14 = Tw2GuestWord(base, parent + 0x14u);
  if (seen < 8u) {
    LOGI("entry probe 0x%08X: call %llu self=0x%08X parent=0x%08X parent+0x14=0x%08X lr=0x%08X host_caller=%p",
         kRendererInitEntryAddress, seen, self, parent, parent14, static_cast<uint32_t>(ctx.lr),
         __builtin_return_address(0));
  }
}

extern "C" unsigned long long TW2_CalleeSavedCalls();
extern "C" unsigned long long TW2_CalleeSavedRepairs();

std::atomic<unsigned long long> g_ent_sh_exits{0};
std::atomic<unsigned long long> g_ent_sh_load{0};

std::atomic<unsigned long long> g_ac688_calls{0};
std::atomic<unsigned long long> g_ac4e8_calls{0};
std::atomic<unsigned long long> g_ac4e8_exits{0};
std::atomic<unsigned long long> g_acbctrl_calls{0};
std::atomic<unsigned long long> g_ac4e8_returns{0};
std::atomic<unsigned long long> g_ac688_exits{0};

extern "C" const char* TW2_EntryProbeReport() {
  static char out[768];
  std::snprintf(out, sizeof(out),
                "entry probes: state handler 0x%08X calls %llu, exits %llu, load probe %llu | renderer init "
                "0x%08X calls %llu | chain: 0x828AC688 entries %llu exits %llu, 0x828AC4E8 entries %llu returns %llu "
                "exits %llu, bctrl %llu | callee-saved guard: walks %llu repairs %llu",
                kStateHandlerEntryAddress, g_ent_sh_calls.load(std::memory_order_relaxed),
                g_ent_sh_exits.load(std::memory_order_relaxed), g_ent_sh_load.load(std::memory_order_relaxed),
                kRendererInitEntryAddress, g_ent_ri_calls.load(std::memory_order_relaxed),
                g_ac688_calls.load(std::memory_order_relaxed), g_ac688_exits.load(std::memory_order_relaxed),
                g_ac4e8_calls.load(std::memory_order_relaxed), g_ac4e8_returns.load(std::memory_order_relaxed),
                g_ac4e8_exits.load(std::memory_order_relaxed), g_acbctrl_calls.load(std::memory_order_relaxed),
                TW2_CalleeSavedCalls(), TW2_CalleeSavedRepairs());
  return out;
}

// tw2de (2026-12-18): the exit half of the body probe. The entry probe counts how often 0x828A33B8 is entered;
// this one counts how often it leaves. If the bctrl at 0x828A33F0 runs more often than the body is entered, then
// something is executing that function without entering it, which in this port means the interpreter's walk.
extern "C" void TW2_EntryProbe_StateHandlerExit(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ent_sh_exits.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("exit probe 0x%08X: exit %llu r3=0x%08X r31=0x%08X r1=0x%08X", kStateHandlerEntryAddress, seen,
         static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r31.u64), static_cast<uint32_t>(ctx.r1.u32));
  }
  (void)base;
}

// tw2de (2026-12-18): the probe that reads the load itself. Inserted by tools/patches/tw2_entry_probes.py directly
// after the statement the guest instruction `lwz r3,0x37c(r31)` compiles to, so it sees exactly what that load left
// in r3 and what r31 held at that moment. The entry probe cannot answer this, and an exit probe could not either:
// the generated body ends each blr with `return;`, so a call placed before the closing brace is dead code.
extern "C" void TW2_EntryProbe_AfterLoad(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ent_sh_load.fetch_add(1, std::memory_order_relaxed);
  const uint32_t self = static_cast<uint32_t>(ctx.r31.u64);
  uint32_t field = 0xFFFFFFFFu;
  uint32_t vtbl = 0xFFFFFFFFu;
  uint32_t slot4 = 0xFFFFFFFFu;
  if (base != nullptr && self >= 0x1000u) {
    field = Tw2GuestWord(base, self + 0x37Cu);
    if (field >= 0x1000u) {
      vtbl = Tw2GuestWord(base, field);
      if (vtbl >= 0x1000u && vtbl < 0xFFFFFFF0u) slot4 = Tw2GuestWord(base, vtbl + 0x10u);
    }
  }
  if (seen < 12u) {
    LOGI("load probe 0x828A33DC: call %llu r31=0x%08X r3=0x%08X field=0x%08X vtable=0x%08X slot4=0x%08X", seen, self,
         static_cast<uint32_t>(ctx.r3.u64), field, vtbl, slot4);
  }
}

// tw2de (2026-12-18): the chain below the state handler. The load probe put r31 = 2 at the load inside the fourth
// call, and the only code between the entry probe and that load is the bl at 0x828A33D8 into 0x828AC688. These four
// read-only probes walk down that chain: the two entries, the indirect call at 0x828AC55C, and the exit of
// 0x828AC4E8, all printing r3 and r31 so a value moving between them is visible.

extern "C" void TW2_EntryProbe_AC688(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ac688_calls.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("chain 0x828AC688 entry %llu r3=0x%08X r31=0x%08X r1=0x%08X", seen, static_cast<uint32_t>(ctx.r3.u64),
         static_cast<uint32_t>(ctx.r31.u64), static_cast<uint32_t>(ctx.r1.u32));
  }
  (void)base;
}

extern "C" void TW2_EntryProbe_AC4E8(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ac4e8_calls.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("chain 0x828AC4E8 entry %llu r3=0x%08X r31=0x%08X r1=0x%08X", seen, static_cast<uint32_t>(ctx.r3.u64),
         static_cast<uint32_t>(ctx.r31.u64), static_cast<uint32_t>(ctx.r1.u32));
  }
  (void)base;
}

extern "C" void TW2_EntryProbe_AtBctrl(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_acbctrl_calls.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("chain bctrl@0x828AC55C %llu r3=0x%08X r31=0x%08X", seen, static_cast<uint32_t>(ctx.r3.u64),
         static_cast<uint32_t>(ctx.r31.u64));
  }
  (void)base;
}

extern "C" void TW2_RestoreCalleeSaved29(PPCContext& ctx, uint8_t* base);

// tw2de (2026-12-18): placed before the body's own __restgprlr_29 call, which is the last instruction group of
// 0x828AC4E8: `addi r1,r1,0x70` at 0x828AC67C then a tail branch to the restore stub at 0x8286BECC. The stub loads
// r31 from the 8-byte slot at -0x10(r1) (0x8286BED4), so at this point r1 is already the caller's frame and that
// slot is exactly what the restore is about to put into r31. Printing r31 and the slot together separates a clobbered
// register from a corrupted saved frame: if r31 is still the object and the slot is not, the restore is what
// delivers the bad value.
extern "C" void TW2_EntryProbe_AC4E8Exit(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ac4e8_exits.fetch_add(1, std::memory_order_relaxed);
  const uint32_t r1 = static_cast<uint32_t>(ctx.r1.u32);
  uint32_t saved_hi = 0;
  uint32_t saved_lo = 0;
  if (base != nullptr && r1 >= 0x1000u) {
    saved_hi = Tw2GuestWord(base, r1 - 0x10u);
    saved_lo = Tw2GuestWord(base, r1 - 0x0Cu);
  }
  if (seen < 8u) {
    LOGI("chain 0x828AC4E8 exit %llu r3=0x%08X r31=0x%08X r1=0x%08X saved_r31@r1-0x10=0x%08X%08X", seen,
         static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r31.u64), r1, saved_hi, saved_lo);
  }
  // tw2de (2026-12-19): the body's own restore never happens (see TW2_RestoreCalleeSaved29), so this probe - the
  // last statement before the body's dropped tail branch - puts the registers back after reporting them.
  TW2_RestoreCalleeSaved29(ctx, base);
}

// tw2de (2026-12-18): the caller's side of the chain. 0x828AC688 calls 0x828AC4E8 at 0x828AC6C4 with r31 = the
// object; this probe reads r3 and r31 the moment that call comes back, and the exit probe below reads the same pair at
// the function's own epilogue. Together they say whether the callee returned a bad r31 or whether it was already bad
// before the call.
extern "C" void TW2_EntryProbe_AfterAC4E8(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ac4e8_returns.fetch_add(1, std::memory_order_relaxed);
  if (seen < 8u) {
    LOGI("chain after bl 0x828AC4E8 %llu r3=0x%08X r31=0x%08X r1=0x%08X", seen, static_cast<uint32_t>(ctx.r3.u64),
         static_cast<uint32_t>(ctx.r31.u64), static_cast<uint32_t>(ctx.r1.u32));
  }
  (void)base;
}

extern "C" void TW2_EntryProbe_AC688Exit(PPCContext& ctx, uint8_t* base) {
  const unsigned long long seen = g_ac688_exits.fetch_add(1, std::memory_order_relaxed);
  const uint32_t r1 = static_cast<uint32_t>(ctx.r1.u32);
  uint32_t saved_hi = 0;
  uint32_t saved_lo = 0;
  if (base != nullptr && r1 >= 0x1000u) {
    saved_hi = Tw2GuestWord(base, r1 - 0x10u);
    saved_lo = Tw2GuestWord(base, r1 - 0x0Cu);
  }
  if (seen < 8u) {
    LOGI("chain 0x828AC688 exit %llu r3=0x%08X r31=0x%08X r1=0x%08X saved_r31@r1-0x10=0x%08X%08X", seen,
         static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r31.u64), r1, saved_hi, saved_lo);
  }
  TW2_RestoreCalleeSaved29(ctx, base);
}

// tw2de (2026-12-19): __restgprlr_29, in C++, for the two functions whose own copy never runs.
//
// The guest helper at 0x8286BECC is five instructions: ld r29,-0x20(r1); ld r30,-0x18(r1); ld r31,-0x10(r1);
// lwz r12,-8(r1); mtlr r12; blr. Every function that saves through 0x8286BE7C ends with a tail branch to it, and
// in the compiled build the save half happens while the restore half does not: the body of sub_828AC688 calls
// __savegprlr_29 through the PLT and then ends by tail-branching to the probe below, with no __restgprlr_29 call
// anywhere in it. 0x8286BECC is not in src/tw2_guest_function_starts.cpp, so the codegen has no function to send
// that branch to and the branch is dropped.
//
// What that costs, measured in the 05:11 run: sub_828AC688 returns with r31 still holding its own r3, so the state
// handler sub_828A33B8 then reads +0x37C from that object instead of the caller's (0x43418800, whose +0x37C is 1),
// and the virtual call it makes from there goes to address 0 - 32,937 times in one run, each answered E_FAIL.
// The save slot still holds the caller's r31 (0x434E4400), which is what this restores.
extern "C" void TW2_RestoreCalleeSaved29(PPCContext& ctx, uint8_t* base) {
  if (base == nullptr) return;
  const uint32_t sp = static_cast<uint32_t>(ctx.r1.u32);
  if (sp < 0x1000u) return;
  auto word64 = [base](uint32_t addr) {
    const uint8_t* q = base + addr;
    return (uint64_t(q[0]) << 56) | (uint64_t(q[1]) << 48) | (uint64_t(q[2]) << 40) | (uint64_t(q[3]) << 32) |
           (uint64_t(q[4]) << 24) | (uint64_t(q[5]) << 16) | (uint64_t(q[6]) << 8) | uint64_t(q[7]);
  };
  ctx.r29.u64 = word64(sp - 0x20u);
  ctx.r30.u64 = word64(sp - 0x18u);
  ctx.r31.u64 = word64(sp - 0x10u);
  ctx.lr = Tw2GuestWord(base, sp - 8u);  // ctx.lr is the plain register value here, not a PPCRegister
}

// 595 (audit D): entry-arg probes for the freeze spin (589-594: guest render
// thread executing 82E09F28 -> 82D102E0 -> bl 8286BE40, r4 sometimes the
// EDFEFFFF mask). Ticker regs are current regs, not entry args, so copy
// dst/src/length and the fence/ring object were unknown. 8286BE40 has no
// recompiled function of its own (no sub_8286BE40 in the 594 .so), but
// 82D102E0 opens with mflr; bl 8286BE40, so its entry r3/r4/r5 are exactly
// what 8286BE40 receives; sub_8286BDD8 is the memcpy cluster's entry.
// First 8 calls, then 1/s, plus a >16 MB r5 (copy-length-shaped) alarm.
// Visible sink only (TW2_PortLog).
extern "C" void TW2_PortLog(const char* msg);
namespace {
bool EntryProbeDue(std::atomic<unsigned long long>& calls, std::atomic<long long>& last_ms) {
  const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8) return true;
  const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
  long long prev = last_ms.load(std::memory_order_relaxed);
  if (now - prev >= 1000 && last_ms.compare_exchange_strong(prev, now, std::memory_order_relaxed))
    return true;
  return false;
}
}  // namespace
// 597: engagement counters. 596's [jobs] body probes printed zero lines for
// the third build while [entry] (same insertion mechanism) fired, and
// InsertCallback never printed at all: silence could not separate "probe
// dead" from "function never entered" from "entered but filtered out"
// (JobWorker returned early on an out-of-range r3, JobCopy on a non-producer
// lr). Every probe now counts unconditionally before any filter, first
// entries log unconditionally, and the rex_boot ticker prints these counts
// every tick ([engage]) from boot -- healthy-phase proof, or proof of
// non-entry while the workers demonstrably wait/release in [stall].
namespace {
std::atomic<unsigned long long> g_engage_job_worker{0};
std::atomic<unsigned long long> g_engage_job_copy{0};
std::atomic<unsigned long long> g_engage_job_copy_producer{0};
std::atomic<unsigned long long> g_engage_insert_cb_guest{0};
std::atomic<unsigned long long> g_engage_d102e0{0};
std::atomic<unsigned long long> g_engage_copy_cluster{0};
}  // namespace
extern "C" const char* TW2_EngageReport() {
  static char line[320];
  std::snprintf(line, sizeof(line),
                "[engage] job_worker_body %llu job_copy_body %llu (producer_lr %llu) insert_cb_guest_body %llu "
                "d102e0 %llu copy_cluster %llu",
                g_engage_job_worker.load(std::memory_order_relaxed),
                g_engage_job_copy.load(std::memory_order_relaxed),
                g_engage_job_copy_producer.load(std::memory_order_relaxed),
                g_engage_insert_cb_guest.load(std::memory_order_relaxed),
                g_engage_d102e0.load(std::memory_order_relaxed),
                g_engage_copy_cluster.load(std::memory_order_relaxed));
  return line;
}
// 597: guest-side InsertCallback body probe (sub_82D14EC8, the renut hook
// address less 0x1080). 596: renut InsertCallback first-call never printed
// while RunReadyCallbacks did. If this body fires and [escape-state] still
// shows cb queued 0, the guest calls InsertCallback but it never reaches
// renut's queue -- the hook-address arm, named. If this stays 0, the guest
// never inserts a callback on this path and the callback theory is dead.
extern "C" void TW2_EntryProbe_InsertCallback(PPCContext& ctx, uint8_t* base) {
  (void)base;
  const unsigned long long n = g_engage_insert_cb_guest.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 8) {
    char line[224];
    std::snprintf(line, sizeof(line),
                  "[cb] guest InsertCallback body ENTER #%llu r3 %08X r4 %08X r5 %08X lr %08X", n,
                  static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r4.u64),
                  static_cast<uint32_t>(ctx.r5.u64), static_cast<uint32_t>(ctx.lr));
    TW2_PortLog(line);
  }
}
extern "C" void TW2_EntryProbe_D102E0(PPCContext& ctx, uint8_t* base) {
  static std::atomic<unsigned long long> calls{0};
  static std::atomic<long long> last_ms{0};
  const uint32_t r3 = static_cast<uint32_t>(ctx.r3.u64);
  const uint32_t r4 = static_cast<uint32_t>(ctx.r4.u64);
  const uint32_t r5 = static_cast<uint32_t>(ctx.r5.u64);
  const uint32_t obj14 = (base != nullptr && r3 >= 0x1000u && r3 < 0x80000000u) ? base[r3 + 0x14u] : 0xFFu;
  const uint32_t obj4 = (base != nullptr && r3 >= 0x1000u && r3 < 0x80000000u)
                            ? Tw2GuestWord(base, r3 + 4u)
                            : 0xFFFFFFFFu;
  const unsigned long long total = g_engage_d102e0.fetch_add(1, std::memory_order_relaxed) + 1;
  if (EntryProbeDue(calls, last_ms)) {
    char line[640];
    // 597: call #N makes the true entry rate visible despite the 1/s log
    // throttle (596: 51 identical lines, rate hidden, CPU 239% suggested a
    // hot loop). The obj dump + caller frame name what the loop keys on:
    // 596 froze at obj+0x14=0x40, obj+4=9 for ~40 s with nobody awake to
    // change them; +0x00/+0x18 and the caller chain are the missing words.
    std::snprintf(line, sizeof(line),
                  "[entry] 82D102E0 (->8286BE40) call #%llu r3 %08X r4 %08X r5 %08X lr %08X obj+0x14 %02X obj+4 %08X",
                  total, r3, r4, r5, static_cast<uint32_t>(ctx.lr), obj14, obj4);
    TW2_PortLog(line);
    if (base != nullptr && r3 >= 0x1000u && r3 < 0x80000000u) {
      const uint32_t sp = static_cast<uint32_t>(ctx.r1.u64);
      const bool sp_ok = sp >= 0x1000u && sp < 0x80000000u;
      const uint32_t back = sp_ok ? Tw2GuestWord(base, sp) : 0;
      const bool back_ok = back >= 0x1000u && back < 0x80000000u;
      std::snprintf(line, sizeof(line),
                    "[entry] 82D102E0 obj %08X words +00 %08X +04 %08X +08 %08X +0C %08X +10 %08X +14 %08X +18 %08X "
                    "+1C %08X +20 %08X | r1 %08X frame back %08X saved+08 %08X saved+10 %08X caller_saved+08 %08X "
                    "r31 %08X r30 %08X r29 %08X",
                    r3, Tw2GuestWord(base, r3), Tw2GuestWord(base, r3 + 4u), Tw2GuestWord(base, r3 + 8u),
                    Tw2GuestWord(base, r3 + 0xCu), Tw2GuestWord(base, r3 + 0x10u), Tw2GuestWord(base, r3 + 0x14u),
                    Tw2GuestWord(base, r3 + 0x18u), Tw2GuestWord(base, r3 + 0x1Cu), Tw2GuestWord(base, r3 + 0x20u),
                    sp, back, sp_ok ? Tw2GuestWord(base, sp + 8u) : 0, sp_ok ? Tw2GuestWord(base, sp + 0x10u) : 0,
                    back_ok ? Tw2GuestWord(base, back + 8u) : 0, static_cast<uint32_t>(ctx.r31.u64),
                    static_cast<uint32_t>(ctx.r30.u64), static_cast<uint32_t>(ctx.r29.u64));
      TW2_PortLog(line);
    }
  }
}
extern "C" void TW2_EntryProbe_CopyCluster(PPCContext& ctx, uint8_t* base) {
  (void)base;
  g_engage_copy_cluster.fetch_add(1, std::memory_order_relaxed);
  static std::atomic<unsigned long long> calls{0};
  static std::atomic<long long> last_ms{0};
  static std::atomic<unsigned> alarms{0};
  const uint32_t r3 = static_cast<uint32_t>(ctx.r3.u64);
  const uint32_t r4 = static_cast<uint32_t>(ctx.r4.u64);
  const uint32_t r5 = static_cast<uint32_t>(ctx.r5.u64);
  const bool huge = r5 > 16u * 1024u * 1024u;
  if (EntryProbeDue(calls, last_ms) || (huge && alarms.fetch_add(1, std::memory_order_relaxed) < 64)) {
    char line[256];
    std::snprintf(line, sizeof(line), "[entry] 8286BDD8 copy-cluster r3 %08X r4 %08X r5 %08X lr %08X%s",
                  r3, r4, r5, static_cast<uint32_t>(ctx.lr), huge ? " HUGE-R5" : "");
    TW2_PortLog(line);
  }
}

// 595: job worker/producer body probes (see tw2_entry_probes.py). The hook
// definitions in renut_engine/cpu may still be bypassed on some call shapes;
// these fire inside the recompiled bodies however the guest arrives, register
// the worker's semaphores for release tracing, and name producer submissions.
extern "C" void TW2_RegisterJobSemaphore(uint32_t worker, uint32_t start, uint32_t done);
extern "C" void TW2_EntryProbe_JobWorker(PPCContext& ctx, uint8_t* base) {
  // 597: count + log BEFORE the r3 range filter (596 zero lines could have
  // been this early return); field reads stay guarded.
  const unsigned long long n = g_engage_job_worker.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint32_t worker = static_cast<uint32_t>(ctx.r3.u64);
  const bool ok = worker >= 0x1000u && worker < 0x80000000u && base != nullptr;
  const uint32_t start = ok ? Tw2GuestWord(base, worker + 0xCu) : 0;
  const uint32_t done = ok ? Tw2GuestWord(base, worker + 8u) : 0;
  if (ok && (start != 0 || done != 0))
    TW2_RegisterJobSemaphore(worker, start, done);
  if (n <= 16) {
    char line[224];
    std::snprintf(line, sizeof(line),
                  "[jobs] worker body ENTER #%llu worker %08X flag %u start %08X done %08X list %08X lr %08X", n,
                  worker, ok ? Tw2GuestWord(base, worker + 0x10u) : 0, start, done,
                  ok ? Tw2GuestWord(base, worker + 0x14u) : 0, static_cast<uint32_t>(ctx.lr));
    TW2_PortLog(line);
  }
}
extern "C" void TW2_EntryProbe_JobCopy(PPCContext& ctx, uint8_t* base) {
  (void)base;
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  // 597: count every entry and log the first 16 whatever the lr (596 zero
  // lines could have been this producer-lr filter alone -- the -0x1080
  // lesson). Producer-range copies keep their 1/s submit line below.
  const unsigned long long total = g_engage_job_copy.fetch_add(1, std::memory_order_relaxed) + 1;
  if (total <= 16) {
    char line[224];
    std::snprintf(line, sizeof(line), "[jobs] copy body ENTER #%llu lr %08X r3 %08X r4 %08X r5 %08X", total, lr,
                  static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r4.u64),
                  static_cast<uint32_t>(ctx.r5.u64));
    TW2_PortLog(line);
  }
  if (lr < 0x82F78B00u || lr > 0x82F78E00u) return;  // producer share copies only
  g_engage_job_copy_producer.fetch_add(1, std::memory_order_relaxed);
  static std::atomic<unsigned long long> calls{0};
  static std::atomic<long long> last_ms{0};
  const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
  long long prev = last_ms.load(std::memory_order_relaxed);
  if (n > 8 && !(now - prev >= 1000 &&
                 last_ms.compare_exchange_strong(prev, now, std::memory_order_relaxed)))
    return;
  char line[224];
  std::snprintf(line, sizeof(line), "[jobs] producer submit copy #%llu lr %08X %u entries %08X <- %08X",
                n, lr, static_cast<uint32_t>(ctx.r5.u64) / 4u,
                static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r4.u64));
  TW2_PortLog(line);
}
