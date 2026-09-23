#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>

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
    // Nothing leaked into RAM at the masked address (0x70000000 & 0x1FFFFFFF = 0x10000000,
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

    // Just past the window is not scratchpad: segment 0x7 outside the window is unmapped
    // (reads 0) and must not alias spr[0].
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

// ------------------------------------------------------------------------------ M3.3 aliases
// ps2tek EE memory map + ps2sdk's _InitTLB: 0x20000000 uncached and 0x30000000 uncached-
// accelerated (UCAB) alias RAM; KSEG0/KSEG1 (0x80000000/0xA0000000) mirror the physical map.
// The UCAB alias is 0x1xxxxxxx after a plain `& 0x1FFFFFFF`, i.e. the MMIO window: the decode
// must look at the top bits first (recomp/mem.h).

TEST_CASE("mem: every RAM alias (0x0/0x2/0x3/0x8/0xA) reaches the same byte, every width") {
    CtxHolder h;
    Ctx* c = h.ctx;
    const u32 bases[] = {0x00000000u, 0x20000000u, 0x30000000u, 0x80000000u, 0xA0000000u};
    for (u32 wb : bases) {
        // Write through one alias, read through all of them.
        const u32 off = 0x00123450u + (wb >> 24);  // a distinct qword-aligned slot per writer
        const u32 slot = off & ~0xFu;
        mem_write8(c, wb + slot, 0x5A);
        mem_write16(c, wb + slot + 2, 0xBEEF);
        mem_write32(c, wb + slot + 4, 0x11223344u);
        mem_write64(c, wb + slot + 8, 0x8877665544332211ull);
        for (u32 rb : bases) {
            CAPTURE(wb);
            CAPTURE(rb);
            CHECK(mem_read8(c, rb + slot) == 0x5A);
            CHECK(mem_read16(c, rb + slot + 2) == 0xBEEF);
            CHECK(mem_read32(c, rb + slot + 4) == 0x11223344u);
            CHECK(mem_read64(c, rb + slot + 8) == 0x8877665544332211ull);
            const u128 q = mem_read128(c, rb + slot + 7);  // lq ignores the low 4 bits
            CHECK(q.d[1] == 0x8877665544332211ull);
            CHECK(mem_host_ptr(c, rb + slot, 16) == c->ram + slot);
        }
        CHECK(c->ram[slot] == 0x5A);
    }
    u128 v{};
    v.d[0] = 0x0123456789ABCDEFull;
    v.d[1] = 0xFEDCBA9876543210ull;
    mem_write128(c, 0x30200008u, v);  // sq through UCAB, masked to 0x30200000
    CHECK(mem_read64(c, 0x00200000u) == 0x0123456789ABCDEFull);
    CHECK(mem_read64(c, 0xA0200008u) == 0xFEDCBA9876543210ull);
}

TEST_CASE("mem: UCAB covers all 32 MB of RAM and never reaches MMIO") {
    CtxHolder h;
    Ctx* c = h.ctx;
    // First and last qword of RAM through 0x30000000.
    mem_write32(c, 0x30000000u, 0xA0A0A0A0u);
    CHECK(mem_read32(c, 0x00000000u) == 0xA0A0A0A0u);
    u128 last{};
    last.d[0] = 0x77;
    last.d[1] = 0x88;
    mem_write128(c, 0x31FFFFF0u, last);
    CHECK(mem_read64(c, 0x01FFFFF0u) == 0x77);
    CHECK(mem_read64(c, 0x01FFFFF8u) == 0x88);
    // 0x31000000 is RAM offset 16 MB. With the old `& 0x1FFFFFFF` fold it was 0x11000000, the
    // VU0 micro memory (an MMIO-side store): that must stay untouched.
    const u32 vu0_before = mem_read32(c, 0x11000000u);
    mem_write32(c, 0x31000000u, 0xC0FFEE00u);
    CHECK(mem_read32(c, 0x01000000u) == 0xC0FFEE00u);
    CHECK(mem_read32(c, 0x11000000u) == vu0_before);
    // 0x3000F180 would have been the SIO TX register; it is RAM 0xF180.
    mem_write8(c, 0x3000F180u, 'x');
    CHECK(c->ram[0xF180] == 'x');
    // Past 32 MB the alias is unmapped (reads 0, writes dropped), not MMIO and not a RAM mirror.
    mem_write32(c, 0x32000000u, 0xFFFFFFFFu);
    CHECK(mem_read32(c, 0x32000000u) == 0);
    CHECK(mem_read32(c, 0x00000000u) == 0xA0A0A0A0u);
    mem_write32(c, 0x3F000000u, 0x12345678u);
    CHECK(mem_read32(c, 0x3F000000u) == 0);
    CHECK(mem_host_ptr(c, 0x32000000u, 4) == nullptr);
    // An access straddling the end of the alias is not a RAM access.
    CHECK(mem_host_ptr(c, 0x31FFFFFCu, 8) == nullptr);
    CHECK(mem_host_ptr(c, 0x31FFFFFCu, 4) == c->ram + 0x01FFFFFCu);
    CHECK_FALSE(mem_is_mmio(0x30000000u));
    CHECK_FALSE(mem_is_mmio(0x3000F180u));
    CHECK_FALSE(mem_is_mmio(0x32000000u));
}

TEST_CASE("mem: MMIO is reached only through segments 0x1, 0x9 and 0xB") {
    CtxHolder h;
    Ctx* c = h.ctx;
    // VU0 micro memory (plain MMIO-side storage) through KUSEG, KSEG0 and KSEG1.
    mem_write32(c, 0x11000010u, 0x01010101u);
    CHECK(mem_read32(c, 0x91000010u) == 0x01010101u);
    mem_write32(c, 0xB1000014u, 0x02020202u);
    CHECK(mem_read32(c, 0x11000014u) == 0x02020202u);
    CHECK(mem_is_mmio(0x10000000u));
    CHECK(mem_is_mmio(0x1000F180u));
    CHECK(mem_is_mmio(0x9000F180u));
    CHECK(mem_is_mmio(0xB000F180u));
    CHECK(mem_is_mmio(0x1FBFFFFCu));
    // The BIOS window is not MMIO (unmapped) in any segment.
    CHECK_FALSE(mem_is_mmio(0x1FC00000u));
    CHECK_FALSE(mem_is_mmio(0xBFC00000u));
    // Segments whose masked address is 0x1xxxxxxx but that are neither I/O nor UCAB: unmapped.
    for (u32 seg : {0x5u, 0xDu, 0xFu}) {
        const u32 a = (seg << 28) | 0x01000018u;  // would fold onto VU0 micro 0x11000018
        CAPTURE(a);
        CHECK_FALSE(mem_is_mmio(a));
        mem_write32(c, a, 0xBADBAD00u);
        CHECK(mem_read32(c, a) == 0);
        CHECK(mem_read32(c, 0x11000018u) == 0);
    }
    // The non-scratchpad rest of segment 0x7 is unmapped too (it used to fold onto MMIO).
    CHECK_FALSE(mem_is_mmio(0x70004000u));
    CHECK_FALSE(mem_is_mmio(0x7000F180u));
    mem_write32(c, 0x71000018u, 0x0BADu);
    CHECK(mem_read32(c, 0x11000018u) == 0);
    // RAM segments are never MMIO.
    for (u32 a : {0x00100000u, 0x20100000u, 0x80100000u, 0xA0100000u, 0x30100000u}) CHECK_FALSE(mem_is_mmio(a));
}

TEST_CASE("mem: instruction fetch pointer through UCAB and uncached aliases") {
    CtxHolder h;
    Ctx* c = h.ctx;
    mem_write32(c, 0x00100000u, 0x03E00008u);  // jr ra
    for (u32 a : {0x00100000u, 0x20100000u, 0x30100000u, 0x80100000u, 0xA0100000u}) {
        const u8* p = mem_host_ptr(c, a, 4);
        REQUIRE(p != nullptr);
        u32 w;
        std::memcpy(&w, p, 4);
        CHECK(w == 0x03E00008u);
    }
}
