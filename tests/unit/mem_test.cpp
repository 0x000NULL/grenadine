#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdint>
#include <cstring>

#include "recomp/ctx.h"
#include "recomp/mem.h"

using namespace recomp;
using namespace recomp::rt;

namespace {
struct CtxHolder {
    Ctx* ctx = ctx_create();
    ~CtxHolder() { ctx_destroy(ctx); }
};
}  // namespace

TEST_CASE("mem: ctx_create zeroes state and ctx_reset sets pc") {
    CtxHolder h;
    REQUIRE(h.ctx != nullptr);
    CHECK(h.ctx->ram != nullptr);
    CHECK(h.ctx->spr != nullptr);
    CHECK((reinterpret_cast<std::uintptr_t>(h.ctx->ram) & 15) == 0);
    CHECK((reinterpret_cast<std::uintptr_t>(h.ctx->spr) & 15) == 0);
    CHECK(h.ctx->pc == 0);
    CHECK(h.ctx->cycles == 0);
    CHECK_FALSE(h.ctx->exited);
    CHECK(h.ctx->gpr[0].d[0] == 0);
    CHECK(h.ctx->gpr[0].d[1] == 0);

    h.ctx->gpr[5].d[0] = 42;
    mem_write32(h.ctx, 0x00100000, 0x11223344);
    ctx_reset(h.ctx, 0x00100000);
    CHECK(h.ctx->pc == 0x00100000);
    CHECK(h.ctx->gpr[5].d[0] == 0);
    CHECK(mem_read32(h.ctx, 0x00100000) == 0);
    CHECK(h.ctx->ram != nullptr);
}

TEST_CASE("mem: ram fast path round-trips every width, little-endian") {
    CtxHolder h;
    Ctx* c = h.ctx;
    mem_write8(c, 0x00100000, 0xAB);
    CHECK(mem_read8(c, 0x00100000) == 0xAB);
    mem_write16(c, 0x00100010, 0x1234);
    CHECK(mem_read16(c, 0x00100010) == 0x1234);
    CHECK(mem_read8(c, 0x00100010) == 0x34);
    CHECK(mem_read8(c, 0x00100011) == 0x12);
    mem_write32(c, 0x00100020, 0xDEADBEEF);
    CHECK(mem_read32(c, 0x00100020) == 0xDEADBEEF);
    CHECK(mem_read16(c, 0x00100022) == 0xDEAD);
    mem_write64(c, 0x00100030, 0x0123456789ABCDEFull);
    CHECK(mem_read64(c, 0x00100030) == 0x0123456789ABCDEFull);
    CHECK(mem_read32(c, 0x00100034) == 0x01234567u);

    // Unaligned access is allowed at M0 (memcpy path).
    mem_write32(c, 0x00100041, 0xCAFEBABE);
    CHECK(mem_read32(c, 0x00100041) == 0xCAFEBABE);
    CHECK(mem_read8(c, 0x00100041) == 0xBE);
    CHECK(mem_read8(c, 0x00100044) == 0xCA);

    // The data landed in the flat RAM buffer at the physical offset.
    CHECK(c->ram[0x00100000] == 0xAB);
    CHECK(c->ram[0x00100020] == 0xEF);
}

TEST_CASE("mem: 128-bit access masks the low four address bits") {
    CtxHolder h;
    Ctx* c = h.ctx;
    u128 q{};
    q.w[0] = 0x00000001;
    q.w[1] = 0x00000002;
    q.w[2] = 0x00000003;
    q.w[3] = 0x00000004;
    // Misaligned store lands at the 16-byte-aligned address.
    mem_write128(c, 0x00200007, q);
    CHECK(mem_read32(c, 0x00200000) == 1);
    CHECK(mem_read32(c, 0x00200004) == 2);
    CHECK(mem_read32(c, 0x00200008) == 3);
    CHECK(mem_read32(c, 0x0020000C) == 4);
    CHECK(mem_read8(c, 0x00200010) == 0);

    // Misaligned load reads the aligned quadword.
    const u128 r = mem_read128(c, 0x0020000F);
    CHECK(r.w[0] == 1);
    CHECK(r.w[1] == 2);
    CHECK(r.w[2] == 3);
    CHECK(r.w[3] == 4);
    CHECK(r.d[1] == 0x0000000400000003ull);
}

TEST_CASE("mem: scratchpad window maps to spr, not ram") {
    CtxHolder h;
    Ctx* c = h.ctx;
    mem_write32(c, 0x70000000, 0x5EAD0000);
    mem_write32(c, 0x70003FFC, 0x5EAD3FFC);
    CHECK(mem_read32(c, 0x70000000) == 0x5EAD0000);
    CHECK(mem_read32(c, 0x70003FFC) == 0x5EAD3FFC);
    CHECK(c->spr[0] == 0x00);
    CHECK(c->spr[3] == 0x5E);
    CHECK(c->spr[kSprSize - 1] == 0x5E);
    // Nothing leaked into RAM at the masked address (0x70000000 & 0x1FFFFFFF = 0x10000000 is MMIO,
    // but the whole 32 MB must still be untouched).
    bool ram_clean = true;
    for (u32 i = 0; i < kRamSize && ram_clean; i += 4096) ram_clean = c->ram[i] == 0;
    CHECK(ram_clean);

    u128 q{};
    q.d[0] = 0x1111111122222222ull;
    q.d[1] = 0x3333333344444444ull;
    mem_write128(c, 0x70001008, q);  // masked to 0x70001000
    CHECK(mem_read64(c, 0x70001000) == 0x1111111122222222ull);
    CHECK(mem_read64(c, 0x70001008) == 0x3333333344444444ull);

    // Just past the window is not scratchpad: 0x70004000 & 0x1FFFFFFF = 0x10004000 (MMIO,
    // unhandled -> reads 0) and must not alias spr[0].
    CHECK(mem_read32(c, 0x70004000) == 0);
}

TEST_CASE("mem: KUSEG/KSEG0/KSEG1 aliases hit the same RAM byte") {
    CtxHolder h;
    Ctx* c = h.ctx;
    mem_write8(c, 0x00123456, 0x7A);
    CHECK(mem_read8(c, 0x00123456) == 0x7A);
    CHECK(mem_read8(c, 0x20123456) == 0x7A);
    CHECK(mem_read8(c, 0x80123456) == 0x7A);
    CHECK(mem_read8(c, 0xA0123456) == 0x7A);
    CHECK(c->ram[0x00123456] == 0x7A);

    mem_write16(c, 0xA0123460, 0xBEEF);
    CHECK(mem_read16(c, 0x00123460) == 0xBEEF);
    CHECK(mem_read16(c, 0x80123460) == 0xBEEF);
}

TEST_CASE("mem: unmapped reads return 0 and unmapped writes are ignored") {
    CtxHolder h;
    Ctx* c = h.ctx;
    // Between the end of RAM and the MMIO base.
    CHECK(mem_read8(c, 0x02000000) == 0);
    CHECK(mem_read32(c, 0x08000000) == 0);
    CHECK(mem_read64(c, 0x0FFFFFF8) == 0);
    mem_write32(c, 0x08000000, 0xFFFFFFFF);
    CHECK(mem_read32(c, 0x08000000) == 0);
    // BIOS window.
    CHECK(mem_read32(c, 0x1FC00000) == 0);
    CHECK(mem_read32(c, 0xBFC00000) == 0);
    mem_write32(c, 0xBFC00000, 0x12345678);
    CHECK(mem_read32(c, 0xBFC00000) == 0);
    // An access straddling the end of RAM is not a RAM access.
    mem_write64(c, 0x01FFFFFC, 0xFFFFFFFFFFFFFFFFull);
    CHECK(mem_read32(c, 0x01FFFFFC) == 0);
    const u128 q = mem_read128(c, 0x05000000);
    CHECK(q.d[0] == 0);
    CHECK(q.d[1] == 0);
    // The last quadword of RAM is still reachable.
    u128 last{};
    last.d[0] = 0x55;
    last.d[1] = 0x66;
    mem_write128(c, 0x01FFFFF0, last);
    CHECK(mem_read64(c, 0x01FFFFF0) == 0x55);
    CHECK(mem_read64(c, 0x01FFFFF8) == 0x66);
}
