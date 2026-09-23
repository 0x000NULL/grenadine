// COP0 model (M1.6) and the EE view of VU memory (M1.15).
//
// The performance-counter rows replay ps2autotests cpu/ee_cop0/performance (ISC) through the
// interpreter with hand-assembled MFPS/MTPS/MFPC/MTPC words, and compare against the
// real-hardware performance.expected lines quoted next to each check. Expected values are written
// out by hand, never computed with the model's own helpers.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <cstring>
#include <initializer_list>

#include "ps2/interp.h"
#include "ps2/mmio.h"
#include "ps2/r5900_ops.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "support/asm.h"

using namespace recomp;
using namespace recomp::rt;
using recomp::test::mk_itype;
using recomp::test::mk_rtype;

namespace {

constexpr u32 kBase = 0x00100000u;
constexpr u32 kBreak = 0x0000000Du;
constexpr u32 kNop = 0u;

// COP0 moves (op 0x10, rs 0 = MF, 4 = MT). Register 25 with bit 0 = 1 is a counter (MFPC/MTPC),
// bit 0 = 0 the control register (MFPS/MTPS); bits 5..1 the index — the encodings found in the
// upstream performance.elf.
constexpr u32 mfc0(u32 rt, u32 rd) { return mk_rtype(0x10, 0, rt, rd, 0, 0); }
constexpr u32 mtc0(u32 rt, u32 rd) { return mk_rtype(0x10, 4, rt, rd, 0, 0); }
constexpr u32 mfps(u32 rt, u32 idx) { return mk_rtype(0x10, 0, rt, 25, 0, idx << 1); }
constexpr u32 mtps(u32 rt, u32 idx) { return mk_rtype(0x10, 4, rt, 25, 0, idx << 1); }
constexpr u32 mfpc(u32 rt, u32 idx) { return mk_rtype(0x10, 0, rt, 25, 0, (idx << 1) | 1u); }
constexpr u32 mtpc(u32 rt, u32 idx) { return mk_rtype(0x10, 4, rt, 25, 0, (idx << 1) | 1u); }
static_assert(mfps(2, 0) == 0x4002C800u);
static_assert(mtpc(2, 31) == 0x4082C83Fu);

// PCCR bits, as the driver's RegPCCR enum names them.
constexpr u32 kExl0 = 1u << 1, kK0 = 1u << 2, kS0 = 1u << 3, kU0 = 1u << 4, kEv0Cycle = 1u << 5;
constexpr u32 kEv0None = 16u << 5;
constexpr u32 kExl1 = 1u << 11, kK1 = 1u << 12, kS1 = 1u << 13, kU1 = 1u << 14, kEv1Cycle = 1u << 15;
constexpr u32 kEv1None = 16u << 15;
constexpr u32 kCte = 1u << 31;
constexpr u32 kAll0 = kExl0 | kK0 | kS0 | kU0;
constexpr u32 kAll1 = kExl1 | kK1 | kS1 | kU1;

struct Cpu {
    Ctx* ctx = ctx_create();
    Cpu() {
        ctx->pc = kBase;
        ps2::mmio_set_sio_sink([](const char*, std::size_t) {});
    }
    ~Cpu() {
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
    void load(std::initializer_list<u32> words) {
        u32 at = kBase;
        for (u32 w : words) {
            mem_write32(ctx, at, w);
            at += 4;
        }
    }
    void run() {
        ps2::interp_run(ctx, 100000);
        CHECK(ctx->exited);
        CHECK(ctx->exit_code == 251);  // every program ends in BREAK
    }
    u64 r(u32 i) const { return ctx->gpr[i].d[0]; }
    void set(u32 i, u64 v) { ctx->gpr[i].d[0] = v; }
};

}  // namespace

// =============================================================== performance counters

TEST_CASE("cop0: pcr0/pcr1/pccr read back as recorded on hardware (performance.expected L2-L4)") {
    Cpu c;
    c.set(4, 0x89ABCDEFu);
    c.set(5, 0x01234567u);
    c.set(6, 0x7FFFFFFFu);
    c.load({mtps(0, 0), mtpc(4, 0), mfpc(10, 0), mtpc(5, 1), mfpc(11, 1), mtps(6, 0), mfps(12, 0), kBreak});
    c.run();
    CHECK(c.r(10) == 0xFFFFFFFF89ABCDEFull);  // L2 "setting pcr0: 89abcdef" (MFPC sign-extends)
    CHECK(c.r(11) == 0x0000000001234567ull);  // L3 "setting pcr1: 01234567"
    CHECK(c.r(12) == 0x00000000000FFBFEull);  // L4 "setting pccr: 000ffbfe"
}

TEST_CASE("cop0: even/odd counter indices map to pcr0/pcr1 (performance.expected L5, L6)") {
    Cpu c;
    c.set(4, 1);
    c.set(5, 2);
    c.load({mtps(0, 0), mtpc(4, 0), mtpc(5, 1), kBreak});
    c.run();
    for (u32 i = 0; i < 32; ++i) {  // L5: "1212...12"
        CAPTURE(i);
        CHECK(ps2::ops::cop0_mfc0(c.ctx, mfpc(2, i), 0) == ((i & 1u) ? 2u : 1u));
    }
    Cpu d;
    d.set(4, 4);
    d.set(5, 5);
    d.load({mtps(0, 0), mtpc(4, 30), mtpc(5, 31), mfpc(10, 6), mfpc(11, 17), kBreak});
    d.run();
    CHECK(d.r(10) == 4);  // L6: "4545...45"
    CHECK(d.r(11) == 5);
}

TEST_CASE("cop0: any mfps index reads pccr; mtps to an index other than 0 is ignored (L7, L8)") {
    Cpu c;
    c.set(4, kEv0Cycle | kEv1Cycle);
    c.set(5, kEv0None | kEv1None);
    c.load({mtps(4, 0), mfps(10, 31), mtps(0, 0), mtps(5, 15), mfps(11, 0), kBreak});
    c.run();
    CHECK(c.r(10) == 0x00008020u);  // L7
    CHECK(c.r(11) == 0x00000000u);  // L8
}

TEST_CASE("cop0: counters advance on processor cycles only with CTE and a matching mode bit (L9-L12)") {
    // testCounterChange: reset, enable with `spec`, run nops, disable, read both counters. The
    // Cpu runs with Status = 0: kernel mode, so the K bits decide.
    struct Row {
        u32 spec;
        bool changed0, changed1;
    };
    const Row rows[] = {
        {kAll0 | kEv0Cycle, true, false},                          // L9
        {kAll1 | kEv1Cycle, false, true},                          // L10
        {kAll0 | kEv0Cycle | kAll1 | kEv1Cycle, true, true},       // L11
        {kEv0Cycle | kEv1Cycle, false, false},                     // L12
    };
    for (const Row& row : rows) {
        CAPTURE(row.spec);
        Cpu c;
        c.set(4, kCte | row.spec);
        c.load({mtps(0, 0), mtpc(0, 0), mtpc(0, 1), mtps(4, 0), kNop, kNop, kNop, kNop, mtps(0, 0),
                mfpc(10, 0), mfpc(11, 1), kBreak});
        c.run();
        // Enabled from the enabling MTPS to the disabling one: 4 nops + the disabling MTPS = 5
        // one-cycle instructions (ctx->cycles already includes the accessing instruction).
        CHECK(c.r(10) == (row.changed0 ? 5u : 0u));
        CHECK(c.r(11) == (row.changed1 ? 5u : 0u));
    }
}

TEST_CASE("cop0: the mode filter follows Status (EXL, kernel, supervisor, user)") {
    struct Row {
        u32 status;
        u32 bit;  // the PCCR counter-0 mode bit that must be set for counting
    };
    const Row rows[] = {{0x00000000u, kK0}, {0x00000008u, kS0}, {0x00000010u, kU0},
                        {0x00000002u, kExl0}, {0x00000012u, kExl0}, {0x00000004u, kExl0}};
    for (const Row& row : rows) {
        CAPTURE(row.status);
        for (const u32 bit : {kExl0, kK0, kS0, kU0}) {
            CAPTURE(bit);
            Cpu c;
            c.set(3, row.status);
            c.set(4, kCte | kEv0Cycle | bit);
            c.load({mtc0(3, 12), mtps(4, 0), kNop, kNop, mfpc(10, 0), kBreak});
            c.run();
            CHECK(c.r(10) == (bit == row.bit ? 3u : 0u));  // 2 nops + the reading MFPC
        }
    }
    // KSU = 3 (undefined) matches no mode bit.
    Cpu c;
    c.set(3, 0x00000018u);
    c.set(4, kCte | kEv0Cycle | kAll0);
    c.load({mtc0(3, 12), mtps(4, 0), kNop, mfpc(10, 0), kBreak});
    c.run();
    CHECK(c.r(10) == 0);
}

TEST_CASE("cop0: events other than processor cycles do not count; counters wrap at 32 bits") {
    Cpu c;
    c.set(4, kCte | kAll0 | (2u << 5) | kAll1 | kEv1None);
    c.load({mtps(4, 0), kNop, kNop, mfpc(10, 0), mfpc(11, 1), kBreak});
    c.run();
    CHECK(c.r(10) == 0);
    CHECK(c.r(11) == 0);

    Cpu w;
    w.set(4, 0xFFFFFFFEu);
    w.set(5, kCte | kAll0 | kEv0Cycle);
    w.load({mtpc(4, 0), mtps(5, 0), kNop, kNop, kNop, mfpc(10, 0), kBreak});
    w.run();
    CHECK(w.r(10) == 2);  // 0xFFFFFFFE + 4 cycles
}

TEST_CASE("cop0: the helpers see translated code's pending block cycles like interpreted ones") {
    // Translated code has not added its block's cycles to ctx->cycles yet; it passes them as
    // `pending`. The same access at the same guest time must give the same value either way.
    Ctx* a = ctx_create();
    Ctx* b = ctx_create();
    a->cycles = 100;  // interpreter: clock already advanced past the accessing instruction
    b->cycles = 90;   // translated: 10 cycles of this block still pending
    const u32 enable = kCte | kAll0 | kEv0Cycle;
    ps2::ops::cop0_mtc0(a, mtps(4, 0), enable, 0);
    ps2::ops::cop0_mtc0(b, mtps(4, 0), enable, 10);
    a->cycles = 150;
    b->cycles = 140;
    CHECK(ps2::ops::cop0_mfc0(a, mfpc(2, 0), 0) == 50u);
    CHECK(ps2::ops::cop0_mfc0(b, mfpc(2, 0), 10) == 50u);
    CHECK(ps2::ops::cop0_mfc0(a, mfc0(2, 9), 0) == 150u);
    CHECK(ps2::ops::cop0_mfc0(b, mfc0(2, 9), 10) == 150u);
    ctx_destroy(a);
    ctx_destroy(b);
}

// ======================================================================= other registers

TEST_CASE("cop0: Count ticks with the cycle clock; MTC0 Count rebases it") {
    Cpu c;
    c.set(3, 1000);
    c.load({mfc0(10, 9), kNop, kNop, mfc0(11, 9), mtc0(3, 9), kNop, mfc0(12, 9), kBreak});
    c.run();
    CHECK(c.r(10) == 1);     // the first instruction: clock 1 after it
    CHECK(c.r(11) == 4);
    CHECK(c.r(12) == 1002);  // written 1000, then a nop and the reading mfc0
}

TEST_CASE("cop0: storage registers, read-only BadVAddr, Compare clears the timer pending bit") {
    Cpu c;
    c.set(3, 0x12345678u);
    c.set(4, 0x00008000u);  // Cause.IP7 (timer pending)
    c.load({mtc0(3, 16), mfc0(10, 16),   // Config
            mtc0(3, 30), mfc0(11, 30),   // ErrorEPC
            mtc0(3, 28), mfc0(12, 28),   // TagLo
            mtc0(3, 8), mfc0(13, 8),     // BadVAddr: read-only
            mtc0(4, 13), mtc0(3, 11), mfc0(14, 13), mfc0(15, 11),  // Compare write clears IP7
            mtc0(3, 15), mfc0(16, 15),   // PRId: not modelled, reads 0
            mtc0(3, 7), mfc0(17, 7),     // reserved
            kBreak});
    c.run();
    CHECK(c.r(10) == 0x12345678u);
    CHECK(c.r(11) == 0x12345678u);
    CHECK(c.r(12) == 0x12345678u);
    CHECK(c.r(13) == 0);
    CHECK(c.r(14) == 0);
    CHECK(c.r(15) == 0x12345678u);
    CHECK(c.r(16) == 0);
    CHECK(c.r(17) == 0);
    CHECK(ps2::ops::cop0_modelled(16));
    CHECK_FALSE(ps2::ops::cop0_modelled(15));
    CHECK_FALSE(ps2::ops::cop0_modelled(7));
}

// ===================================================================== VU memory (M1.15)

TEST_CASE("mem: VU0 code/data and VU1 code/data memory are EE-visible storage (ps2tek map)") {
    Ctx* ctx = ctx_create();
    mem_write32(ctx, 0x11004000u, 0x11223344u);           // VU0 data
    CHECK(ctx->vu0_mem[0] == 0x44);
    CHECK(ctx->vu0_mem[3] == 0x11);
    CHECK(mem_read32(ctx, 0x11004000u) == 0x11223344u);
    CHECK(mem_read32(ctx, 0x11005000u) == 0x11223344u);   // 4 KB mirror
    CHECK(mem_read32(ctx, 0x11007000u) == 0x11223344u);
    CHECK(mem_read32(ctx, 0xB1004000u) == 0x11223344u);   // KSEG1 alias
    mem_write16(ctx, 0x11000FFEu, 0xBEEF);                // VU0 code, last halfword
    CHECK(ctx->vu0_micro[0xFFE] == 0xEF);
    CHECK(mem_read16(ctx, 0x11003FFEu) == 0xBEEF);        // mirror
    mem_write64(ctx, 0x11008000u + 0x3FF8u, 0x0102030405060708ull);  // VU1 code, 16 KB
    CHECK(ctx->vu1_micro[0x3FF8] == 0x08);
    mem_write8(ctx, 0x1100C000u + 0x2000u, 0x5A);         // VU1 data, 16 KB (no mirror at 4 KB)
    CHECK(ctx->vu1_mem[0x2000] == 0x5A);
    CHECK(mem_read8(ctx, 0x1100D000u) == 0);
    // lq/sq: two 8-byte halves, low first.
    u128 q;
    q.d[0] = 0x0706050403020100ull;
    q.d[1] = 0x0F0E0D0C0B0A0908ull;
    mem_write128(ctx, 0x11004010u, q);
    for (u32 i = 0; i < 16; ++i) CHECK(ctx->vu0_mem[0x10 + i] == i);
    const u128 back = mem_read128(ctx, 0x11004010u);
    CHECK(back.d[0] == q.d[0]);
    CHECK(back.d[1] == q.d[1]);
    // An unaligned access across the end of a mirror wraps inside the 4 KB memory.
    mem_write32(ctx, 0x11004FFEu, 0xAABBCCDDu);
    CHECK(ctx->vu0_mem[0xFFE] == 0xDD);
    CHECK(ctx->vu0_mem[0xFFF] == 0xCC);
    CHECK(ctx->vu0_mem[0x000] == 0xBB);  // 0x11005000 is the mirror of 0x11004000
    ctx_destroy(ctx);
}

TEST_CASE("mem: EE stores to VU0 data memory are what VILWR reads (vu0_macro/integer path)") {
    // integer.cpp writes its CVI_* constants through the EE at 0x11004000 + 16 * index and then
    // loads them with VILWR; CVI_ONE is vu_mem0 + 0x80 words = byte 0x200, i.e. vi = 0x20.
    Ctx* ctx = ctx_create();
    mem_write32(ctx, 0x11004000u + 0x80u * 4u, 1u);
    CHECK(ps2::ops::vilwr(ctx->vu0_mem, 0x20u, 8u) == 1u);  // .x of the qword at vi = 0x20
    ctx_destroy(ctx);
}
