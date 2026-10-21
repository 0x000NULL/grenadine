// A generated translation unit sees only the memory helpers that take `pending` (review N3,
// DECISIONS #68): src/emit/emit.cpp writes `#define RECOMP_GENERATED_TU 1` before its first
// include, recomp/mem.h then leaves out the pending-less host forms, and ps2::dmac::cpcond0 has
// no default anywhere. So an emitter call site that forgets the block's cycles fails to compile
// instead of silently reading the device at the block's start cycle (DECISIONS #61).
#define RECOMP_GENERATED_TU 1
#include "recomp/gen_support.h"
#include "ps2/dmac.h"

#include <doctest.h>

namespace {

using recomp::u128;
using recomp::u16;
using recomp::u32;
using recomp::u64;
using recomp::u8;
using recomp::rt::Ctx;

// Each concept asks whether the call compiles with the given argument types.
template <class... A> concept Read8 = requires(A... a) { recomp::rt::mem_read8(a...); };
template <class... A> concept Read16 = requires(A... a) { recomp::rt::mem_read16(a...); };
template <class... A> concept Read32 = requires(A... a) { recomp::rt::mem_read32(a...); };
template <class... A> concept Read64 = requires(A... a) { recomp::rt::mem_read64(a...); };
template <class... A> concept Read128 = requires(A... a) { recomp::rt::mem_read128(a...); };
template <class... A> concept Write8 = requires(A... a) { recomp::rt::mem_write8(a...); };
template <class... A> concept Write16 = requires(A... a) { recomp::rt::mem_write16(a...); };
template <class... A> concept Write32 = requires(A... a) { recomp::rt::mem_write32(a...); };
template <class... A> concept Write64 = requires(A... a) { recomp::rt::mem_write64(a...); };
template <class... A> concept Write128 = requires(A... a) { recomp::rt::mem_write128(a...); };
template <class... A> concept CpCond0 = requires(A... a) { ps2::dmac::cpcond0(a...); };

static_assert(Read8<Ctx*, u32, u32> && !Read8<Ctx*, u32>);
static_assert(Read16<Ctx*, u32, u32> && !Read16<Ctx*, u32>);
static_assert(Read32<Ctx*, u32, u32> && !Read32<Ctx*, u32>);
static_assert(Read64<Ctx*, u32, u32> && !Read64<Ctx*, u32>);
static_assert(Read128<Ctx*, u32, u32> && !Read128<Ctx*, u32>);
static_assert(Write8<Ctx*, u32, u8, u32> && !Write8<Ctx*, u32, u8>);
static_assert(Write16<Ctx*, u32, u16, u32> && !Write16<Ctx*, u32, u16>);
static_assert(Write32<Ctx*, u32, u32, u32> && !Write32<Ctx*, u32, u32>);
static_assert(Write64<Ctx*, u32, u64, u32> && !Write64<Ctx*, u32, u64>);
static_assert(Write128<Ctx*, u32, u128, u32> && !Write128<Ctx*, u32, u128>);
static_assert(CpCond0<Ctx*, u32> && !CpCond0<Ctx*>);

}  // namespace

TEST_CASE("gen TU: the memory helpers and cpcond0 have no pending-less form in generated code (N3)") {
    CHECK(true);  // the static_asserts above are the test; this case names it in the run
}
