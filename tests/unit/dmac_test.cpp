// M2.3: the DMAC (ps2/dmac.h). Normal and source-chain transfers (REFE/CNT/NEXT/REF/REFS/CALL/
// RET/END, TTE, TIE+IRQ, resume with QWC > 0), scratchpad channels 8/9, MADR/TADR addressing
// (SPR bit, RAM mirror), the completion timing f(Q) = 16 + 2 * Q EE cycles, D_STAT CIS/CIM
// merged with the SIF module, CPCOND0 for BC0x, DMAC interrupt delivery through the kernel,
// ResetEE, and kintr.elf run to its printed end. Expectations follow ps2tek's DMAC chapter and
// the rules in DECISIONS #23, written independently of the code.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "ingest/ingest.h"

#include "ps2/clock.h"
#include "ps2/dmac.h"
#include "ps2/events.h"
#include "ps2/gs.h"
#include "ps2/interp.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "support/asm.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::rt;
namespace dmac = ps2::dmac;
using test::mk_itype;
using test::mk_rtype;

namespace {

// Channel registers (ps2tek): CHCR +0x00, MADR +0x10, QWC +0x20, TADR +0x30, ASR0/1 +0x40/50,
// SADR +0x80.
constexpr u32 kD8 = 0x1000D000u, kD9 = 0x1000D400u, kD1 = 0x10009000u;
constexpr u32 kChcr = 0x00, kMadr = 0x10, kQwc = 0x20, kTadr = 0x30, kAsr0 = 0x40, kSadr = 0x80;
constexpr u32 kDStat = 0x1000E010u, kDPcr = 0x1000E020u;

constexpr u32 kStr = 1u << 8, kTie = 1u << 7, kTte = 1u << 6, kDir = 1u << 0;
constexpr u32 kChain = 1u << 2;

constexpr u32 kRoot = 0x00100F00u;
constexpr u32 kCallPc = 0x00100800u;
constexpr u32 kLoop = 0x00100000u;
constexpr u32 kHandler = 0x00300000u;
constexpr u32 kCounter = 0x00200000u;  // the handler increments this word
constexpr u32 kSrc = 0x00400000u;      // transfer data / chains live here

std::string g_out;

struct Guest {
    Ctx* ctx = ctx_create();
    Guest() {
        ps2::kernel_reset();
        g_out.clear();
        ps2::mmio_set_sio_sink([](const char* b, std::size_t n) { g_out.append(b, n); });
    }
    ~Guest() {
        ps2::kernel_reset();
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

u64 f(u64 q) { return 16 + 2 * q; }  // DECISIONS #23: setup 8 BUSCLK + 1 BUSCLK per qword

void qw(Ctx* c, u32 addr, u64 lo, u64 hi) {
    mem_write64(c, addr, lo);
    mem_write64(c, addr + 8, hi);
}

/// A source-chain DMAtag (ps2tek): QWC 0-15, ID 28-30, IRQ 31, ADDR 32-62, SPR 63.
u64 tag(u32 id, u32 qwc, u32 addr = 0, bool irq = false) {
    return static_cast<u64>(qwc) | (static_cast<u64>(id) << 28) | (irq ? 1ull << 31 : 0) |
           (static_cast<u64>(addr) << 32);
}

/// Marker qword: its low word identifies it in the scratchpad.
void mark(Ctx* c, u32 addr, u32 id) { qw(c, addr, 0xD0000000u | id, static_cast<u64>(id) << 32); }
u32 spr_word(Ctx* c, u32 off) { return mem_read32(c, 0x70000000u + off); }

bool sys(Ctx* ctx, s32 num, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0, u32 pc = kCallPc) {
    ctx->pc = pc;
    ctx->gpr[3].d[0] = static_cast<u64>(static_cast<s64>(num));
    ctx->gpr[4].d[0] = a0;
    ctx->gpr[5].d[0] = a1;
    ctx->gpr[6].d[0] = a2;
    ctx->gpr[7].d[0] = a3;
    return ps2::kernel_syscall(ctx);
}

void setup_main(Ctx* ctx) {
    REQUIRE(sys(ctx, 0x3C, 0x00150000u, 0x01000000u, 0x10000u, 0, kRoot));  // SetupThread
    ctx->gpr[29].d[0] = ctx->gpr[2].d[0];
    ctx->gpr[28].d[0] = 0x00150000u;
}

void put(Ctx* ctx, u32 at, const std::vector<u32>& words) {
    for (u32 i = 0; i < words.size(); ++i) mem_write32(ctx, at + 4 * i, words[i]);
}

/// Handler: ++*(u32*)kCounter; return 0.
void put_counting_handler(Ctx* ctx) {
    put(ctx, kHandler,
        {
            mk_itype(0x0F, 0, 8, 0x0020),   // lui   t0, 0x0020
            mk_itype(0x23, 8, 9, 0),        // lw    t1, 0(t0)
            mk_itype(0x09, 9, 9, 1),        // addiu t1, t1, 1
            mk_itype(0x2B, 8, 9, 0),        // sw    t1, 0(t0)
            mk_rtype(0, 31, 0, 0, 0, 0x08), // jr    ra
            mk_itype(0x09, 0, 2, 0),        // addiu v0, zero, 0 (slot)
        });
}

/// Starts a toSPR normal transfer of `q` qwords from kSrc to SADR `sadr`.
void start_to_spr(Ctx* c, u32 q, u32 sadr = 0) {
    mem_write32(c, kD9 + kSadr, sadr);
    mem_write32(c, kD9 + kMadr, kSrc);
    mem_write32(c, kD9 + kQwc, q);
    mem_write32(c, kD9 + kChcr, kStr);
}

}  // namespace

// ---------------------------------------------------------------------------- normal mode
TEST_CASE("dmac: toSPR normal mode moves QWC qwords, completes at start + 16 + 2*QWC, sets CIS9") {
    Guest g;
    Ctx* c = g.ctx;
    for (u32 i = 0; i < 4; ++i) mark(c, kSrc + 16 * i, i + 1);
    c->cycles = 1000;
    c->next_event = ~0ull;
    start_to_spr(c, 4, 0x100);
    // The data moves at STR (DECISIONS #23); the observable completion waits for f(4).
    CHECK(spr_word(c, 0x100) == 0xD0000001u);
    CHECK(spr_word(c, 0x130) == 0xD0000004u);
    CHECK(c->next_event == 1000 + f(4));  // completion scheduled in the event queue
    CHECK((mem_read32(c, kD9 + kChcr) & kStr) != 0);
    CHECK((mem_read32(c, kDStat) & (1u << 9)) == 0);
    c->cycles = 1000 + f(4) - 1;
    CHECK((mem_read32(c, kD9 + kChcr) & kStr) != 0);
    CHECK(dmac::next_event() == 1000 + f(4));
    c->cycles = 1000 + f(4);
    CHECK((mem_read32(c, kD9 + kChcr) & kStr) == 0);
    CHECK((mem_read32(c, kDStat) & (1u << 9)) != 0);
    CHECK(mem_read32(c, kD9 + kMadr) == kSrc + 64);  // MADR advanced, QWC consumed
    CHECK(mem_read32(c, kD9 + kQwc) == 0);
    CHECK(mem_read32(c, kD9 + kSadr) == 0x140);
    CHECK(dmac::next_event() == ~0ull);
}

TEST_CASE("dmac: fromSPR normal mode copies scratchpad SADR -> MADR") {
    Guest g;
    Ctx* c = g.ctx;
    for (u32 i = 0; i < 3; ++i) mark(c, 0x70000000u + 0x200 + 16 * i, 0x40 + i);
    mem_write32(c, kD8 + kSadr, 0x200);
    mem_write32(c, kD8 + kMadr, kSrc);
    mem_write32(c, kD8 + kQwc, 3);
    mem_write32(c, kD8 + kChcr, kStr);
    CHECK(mem_read32(c, kSrc) == 0xD0000040u);
    CHECK(mem_read32(c, kSrc + 32) == 0xD0000042u);
    c->cycles += f(3);
    CHECK((mem_read32(c, kD8 + kChcr) & kStr) == 0);
    CHECK((mem_read32(c, kDStat) & (1u << 8)) != 0);
}

TEST_CASE("dmac: MADR bit 31 selects the scratchpad; RAM mirrors every 32 MB; SADR wraps at 16 KB") {
    Guest g;
    Ctx* c = g.ctx;
    // fromSPR into a mirrored RAM address lands at the base address.
    mark(c, 0x70000000u, 7);
    mem_write32(c, kD8 + kSadr, 0);
    mem_write32(c, kD8 + kMadr, 0x02000000u + kSrc);
    mem_write32(c, kD8 + kQwc, 1);
    mem_write32(c, kD8 + kChcr, kStr);
    CHECK(mem_read32(c, kSrc) == 0xD0000007u);
    // toSPR reading the scratchpad itself (MADR bit 31) from its last qword: MADR wraps to 0.
    c->cycles += 100;
    mark(c, 0x70000000u + 0x3FF0, 9);
    mem_write32(c, kD9 + kSadr, 0x1000);
    mem_write32(c, kD9 + kMadr, 0x80000000u | 0x3FF0);
    mem_write32(c, kD9 + kQwc, 2);
    mem_write32(c, kD9 + kChcr, kStr);
    CHECK(spr_word(c, 0x1000) == 0xD0000009u);
    CHECK(spr_word(c, 0x1010) == 0xD0000007u);  // the marker at SPR 0
    // SADR wraps too: RAM -> SPR 0x3FF0, then SPR 0.
    c->cycles += 100;
    mark(c, kSrc + 0x100, 0x21);
    mark(c, kSrc + 0x110, 0x22);
    mem_write32(c, kD9 + kSadr, 0x3FF0);
    mem_write32(c, kD9 + kMadr, kSrc + 0x100);
    mem_write32(c, kD9 + kQwc, 2);
    mem_write32(c, kD9 + kChcr, kStr);
    CHECK(spr_word(c, 0x3FF0) == 0xD0000021u);
    CHECK(spr_word(c, 0x0000) == 0xD0000022u);
    CHECK(mem_read32(c, kD9 + kSadr) == 0x0010);
}

TEST_CASE("dmac: MADR/TADR bits 29-30 are not decoded: 0x2xxxxxxx is RAM, UCAB 0x3xxxxxxx is not") {
    Guest g;
    Ctx* c = g.ctx;
    // toSPR from the uncached alias of kSrc.
    mark(c, kSrc, 0x31);
    mem_write32(c, kD9 + kSadr, 0x200);
    mem_write32(c, kD9 + kMadr, 0x20000000u | kSrc);
    mem_write32(c, kD9 + kQwc, 1);
    mem_write32(c, kD9 + kChcr, kStr);
    CHECK(spr_word(c, 0x200) == 0xD0000031u);
    // A chain whose TADR and REF address use the uncached alias.
    c->cycles += 100;
    mark(c, kSrc + 0x100, 0x32);
    qw(c, kSrc + 0x40, tag(ps2::dmac::kTagRef, 1, 0x20000000u | (kSrc + 0x100)), 0);
    qw(c, kSrc + 0x50, tag(ps2::dmac::kTagEnd, 0), 0);
    mem_write32(c, kD9 + kSadr, 0x300);
    mem_write32(c, kD9 + kTadr, 0x20000000u | (kSrc + 0x40));
    mem_write32(c, kD9 + kQwc, 0);
    mem_write32(c, kD9 + kChcr, kStr | kChain);
    CHECK(spr_word(c, 0x300) == 0xD0000032u);
    // A UCAB virtual address is 0x1xxxxxxx on the DMAC bus: not RAM, reads zeros (logged once).
    // gsKit's dmaKit_send_ucab subtracts 0x30000000 before writing MADR for this reason.
    c->cycles += 100;
    mark(c, kSrc + 0x200, 0x33);
    mem_write32(c, 0x70000000u + 0x400, 0xFFFFFFFFu);
    mem_write32(c, kD9 + kSadr, 0x400);
    mem_write32(c, kD9 + kMadr, 0x30000000u | (kSrc + 0x200));
    mem_write32(c, kD9 + kQwc, 1);
    mem_write32(c, kD9 + kChcr, kStr);
    CHECK(spr_word(c, 0x400) == 0);
    // The CPU side sees the same RAM through all three segments (recomp/mem.h).
    CHECK(mem_read32(c, 0x30000000u | (kSrc + 0x200)) == 0xD0000033u);
}

// ---------------------------------------------------------------------------- source chain
TEST_CASE("dmac: source chain CNT/NEXT/REF/REFS/CALL/RET/END with ASR stack, timing counts tags") {
    Guest g;
    Ctx* c = g.ctx;
    using namespace ps2::dmac;
    // Chain at kSrc:
    //   T0 CNT 1       -> data A (right after the tag); next tag right after the data
    //   T1 NEXT 1, ->T2 -> data B; next tag at T2
    //   T2 REF 1, @RA  -> data C from RA; next tag after T2
    //   T3 REFS 1, @RB -> data D from RB
    //   T4 CALL 1, ->S -> data E; push T5
    //     S0 CALL 0, ->U   (nested: ASP 2)
    //       U0 RET 1     -> data F; pop -> S1
    //     S1 RET 0       -> pop -> T5
    //   T5 END 1       -> data G; end
    const u32 t0 = kSrc, t1 = t0 + 0x20, t2 = 0x00410000u, t3 = t2 + 0x10, t4 = t3 + 0x10, t5 = t4 + 0x20;
    const u32 s0 = 0x00420000u, s1 = s0 + 0x10, u0 = 0x00430000u, ra = 0x00440000u, rb = 0x00450000u;
    qw(c, t0, tag(kTagCnt, 1), 0);
    mark(c, t0 + 0x10, 'A');
    qw(c, t1, tag(kTagNext, 1, t2), 0);
    mark(c, t1 + 0x10, 'B');
    qw(c, t2, tag(kTagRef, 1, ra), 0);
    mark(c, ra, 'C');
    qw(c, t3, tag(kTagRefs, 1, rb), 0);
    mark(c, rb, 'D');
    qw(c, t4, tag(kTagCall, 1, s0), 0);
    mark(c, t4 + 0x10, 'E');
    qw(c, s0, tag(kTagCall, 0, u0), 0);
    qw(c, u0, tag(kTagRet, 1), 0);
    mark(c, u0 + 0x10, 'F');
    qw(c, s1, tag(kTagRet, 0), 0);
    qw(c, t5, tag(kTagEnd, 1), 0);
    mark(c, t5 + 0x10, 'G');

    c->cycles = 5000;
    mem_write32(c, kD9 + kSadr, 0);
    mem_write32(c, kD9 + kQwc, 0);
    mem_write32(c, kD9 + kTadr, t0);
    mem_write32(c, kD9 + kChcr, kStr | kChain);
    const char order[] = "ABCDEFG";
    for (u32 i = 0; i < 7; ++i) {
        INFO("qword ", i);
        CHECK(spr_word(c, 16 * i) == (0xD0000000u | static_cast<u32>(order[i])));
    }
    // 9 tags + 7 data qwords.
    CHECK(dmac::next_event() == 5000 + f(16));
    c->cycles = 5000 + f(16);
    const u32 chcr = mem_read32(c, kD9 + kChcr);
    CHECK((chcr & kStr) == 0);
    CHECK(((chcr >> 4) & 3u) == 0);          // ASP back to 0
    CHECK(((chcr >> 28) & 7u) == kTagEnd);   // CHCR.TAG = bits 16-31 of the last tag
    CHECK(mem_read32(c, kD9 + kAsr0) == t5); // the outer CALL pushed T5
    CHECK(mem_read32(c, kD9 + kMadr) == t5 + 0x20);
    CHECK((mem_read32(c, kDStat) & (1u << 9)) != 0);
}

TEST_CASE("dmac: REFE ends the chain; RET with ASP 0 ends after its data; a third CALL overflows") {
    Guest g;
    Ctx* c = g.ctx;
    using namespace ps2::dmac;
    // REFE: data from its ADDR, then end (the tag after it is never read).
    qw(c, kSrc, tag(kTagRefe, 1, 0x00460000u), 0);
    mark(c, 0x00460000u, 1);
    qw(c, kSrc + 0x10, tag(kTagCnt, 1), 0);
    mark(c, kSrc + 0x20, 2);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain);
    CHECK(spr_word(c, 0) == 0xD0000001u);
    CHECK(spr_word(c, 16) == 0);
    CHECK(mem_read32(c, kD9 + kTadr) == kSrc + 0x10);
    CHECK(dmac::next_event() == c->cycles + f(2));
    c->cycles += f(2);
    CHECK((mem_read32(c, kD9 + kChcr) & kStr) == 0);

    // RET with ASP 0.
    std::memset(c->spr, 0, kSprSize);
    qw(c, kSrc, tag(kTagRet, 1), 0);
    mark(c, kSrc + 0x10, 3);
    mem_write32(c, kD9 + kSadr, 0);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain);
    CHECK(spr_word(c, 0) == 0xD0000003u);
    CHECK(dmac::next_event() == c->cycles + f(2));
    c->cycles += f(2);

    // Three nested CALLs: the third cannot push (ASP is 2) and ends the transfer.
    std::memset(c->spr, 0, kSprSize);
    qw(c, kSrc, tag(kTagCall, 0, kSrc + 0x100), 0);
    qw(c, kSrc + 0x100, tag(kTagCall, 0, kSrc + 0x200), 0);
    qw(c, kSrc + 0x200, tag(kTagCall, 1, kSrc + 0x300), 0);
    mark(c, kSrc + 0x210, 4);
    qw(c, kSrc + 0x300, tag(kTagEnd, 1), 0);
    mark(c, kSrc + 0x310, 5);
    mem_write32(c, kD9 + kSadr, 0);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain);
    CHECK(spr_word(c, 0) == 0xD0000004u);  // the overflowing CALL's own data still moves
    CHECK(spr_word(c, 16) == 0);           // its target is never reached
    CHECK(((dmac::chcr(9) >> 4) & 3u) == 2);
}

TEST_CASE("dmac: TIE + IRQ ends after the tag's data; without TIE the IRQ bit is ignored") {
    Guest g;
    Ctx* c = g.ctx;
    using namespace ps2::dmac;
    qw(c, kSrc, tag(kTagCnt, 1, 0, true), 0);
    mark(c, kSrc + 0x10, 1);
    qw(c, kSrc + 0x20, tag(kTagEnd, 1), 0);
    mark(c, kSrc + 0x30, 2);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain | kTie);
    CHECK(spr_word(c, 0) == 0xD0000001u);
    CHECK(spr_word(c, 16) == 0);
    CHECK(mem_read32(c, kD9 + kTadr) == kSrc + 0x20);  // resumable at the next tag
    c->cycles += f(2);
    CHECK((mem_read32(c, kD9 + kChcr) & kStr) == 0);

    // Same chain without TIE: runs to END.
    std::memset(c->spr, 0, kSprSize);
    mem_write32(c, kD9 + kSadr, 0);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain);
    CHECK(spr_word(c, 16) == 0xD0000002u);
}

TEST_CASE("dmac: TTE hands the tag qword to the device first (SPR_TO stores it)") {
    Guest g;
    Ctx* c = g.ctx;
    using namespace ps2::dmac;
    qw(c, kSrc, tag(kTagEnd, 1), 0x1111222233334444ull);
    mark(c, kSrc + 0x10, 6);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain | kTte);
    CHECK(mem_read64(c, 0x70000000u) == tag(kTagEnd, 1));
    CHECK(mem_read64(c, 0x70000008u) == 0x1111222233334444ull);
    CHECK(spr_word(c, 16) == 0xD0000006u);
    CHECK(dmac::next_event() == c->cycles + f(2));  // the TTE tag counts once
}

TEST_CASE("dmac: chain mode started with QWC > 0 moves MADR first and treats CHCR.TAG as the last tag") {
    Guest g;
    Ctx* c = g.ctx;
    using namespace ps2::dmac;
    mark(c, 0x00470000u, 1);
    qw(c, kSrc, tag(kTagEnd, 1), 0);
    mark(c, kSrc + 0x10, 2);
    // CHCR.TAG says CNT (continue): the pending qword, then the tag at TADR.
    mem_write32(c, kD9 + kMadr, 0x00470000u);
    mem_write32(c, kD9 + kQwc, 1);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain | (kTagCnt << 28));
    CHECK(spr_word(c, 0) == 0xD0000001u);
    CHECK(spr_word(c, 16) == 0xD0000002u);
    c->cycles += f(3);
    // CHCR.TAG says END: only the pending qword.
    std::memset(c->spr, 0, kSprSize);
    mem_write32(c, kD9 + kSadr, 0);
    mem_write32(c, kD9 + kMadr, 0x00470000u);
    mem_write32(c, kD9 + kQwc, 1);
    mem_write32(c, kD9 + kTadr, kSrc);
    mem_write32(c, kD9 + kChcr, kStr | kChain | (kTagEnd << 28));
    CHECK(spr_word(c, 0) == 0xD0000001u);
    CHECK(spr_word(c, 16) == 0);
    CHECK(dmac::next_event() == c->cycles + f(1));
}

TEST_CASE("dmac: clearing STR stops a transfer; unmodelled destination modes leave STR set") {
    Guest g;
    Ctx* c = g.ctx;
    start_to_spr(c, 2);
    mem_write32(c, kD9 + kChcr, 0);  // stop
    c->cycles += 1000;
    CHECK((mem_read32(c, kDStat) & (1u << 9)) == 0);
    CHECK(dmac::next_event() == ~0ull);
    // SPR_FROM destination chain and VIF1 device -> memory are not modelled.
    mem_write32(c, kD8 + kChcr, kStr | kChain);
    mem_write32(c, kD1 + kChcr, kStr);  // DIR = 0
    c->cycles += 1000;
    CHECK((mem_read32(c, kD8 + kChcr) & kStr) != 0);
    CHECK((mem_read32(c, kD1 + kChcr) & kStr) != 0);
    CHECK((mem_read32(c, kDStat) & 0x102u) == 0);
    // VIF1 source (DIR = 1) walks and discards, then completes.
    mem_write32(c, kD1 + kChcr, 0);
    mem_write32(c, kD1 + kQwc, 3);
    mem_write32(c, kD1 + kMadr, kSrc);
    mem_write32(c, kD1 + kChcr, kStr | kDir);
    c->cycles += f(3);
    CHECK((mem_read32(c, kDStat) & 0x2u) != 0);
}

// ----------------------------------------------------------------------------- D_STAT
TEST_CASE("dmac: D_STAT CIS is write-1-to-clear, CIM write-1-to-reverse, shared with the SIF bits") {
    Guest g;
    Ctx* c = g.ctx;
    start_to_spr(c, 1);
    c->cycles += f(1);
    CHECK(mem_read32(c, kDStat) == (1u << 9));
    CHECK(dmac::pending(c) == 0);                 // CIM9 clear
    mem_write32(c, kDStat, 1u << 25);             // reverse CIM9
    CHECK(mem_read32(c, kDStat) == ((1u << 9) | (1u << 25)));
    CHECK(dmac::pending(c) == (1u << 9));
    CHECK(dmac::set_mask(9, false));              // _DisableDmac: old state was enabled
    CHECK(mem_read32(c, kDStat) == (1u << 9));
    mem_write32(c, kDStat, 0xFF1Fu);              // init_scr's clear: every CIS but 5-7
    CHECK(mem_read32(c, kDStat) == 0);
    // SIF0's mask bit is the same storage the SIF module owns.
    CHECK_FALSE(dmac::set_mask(5, true));
    CHECK(mem_read32(c, kDStat) == (1u << 21));
}

TEST_CASE("dmac: CPCOND0 = ((~D_PCR.CPC | CIS) & 0x3FF) == 0x3FF; a bc0f spin ends at the completion") {
    Guest g;
    Ctx* c = g.ctx;
    CHECK(dmac::cpcond0(c, 0u));                    // D_PCR 0: every channel counts as done
    mem_write32(c, kDPcr, 1u << 9);             // dma_channel_fast_waits(9)
    CHECK_FALSE(dmac::cpcond0(c, 0u));
    // libdma's dma_wait_fast: loop: bc0f loop ; nop ; then a BREAK ends the run.
    put(c, kLoop, {mk_itype(0x10, 0x08, 0x00, -1), 0, mk_rtype(0, 0, 0, 0, 0, 0x0D)});
    c->cycles = 20000;
    start_to_spr(c, 8);
    c->pc = kLoop;
    const u64 done = 20000 + f(8);
    ps2::interp_run(c, 100000);
    CHECK(c->exited);
    CHECK(c->exit_code == 251);    // left the loop and hit the BREAK...
    CHECK(c->cycles >= done);
    CHECK(c->cycles < done + 64);  // ...a few units after the completion
    CHECK(dmac::cpcond0(c, 0u));
}

// ---------------------------------------------------------------------- interrupt delivery
TEST_CASE("dmac: a completion raises the channel's DMAC handler through the kernel at a safe point") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    put_counting_handler(c);
    put(c, kLoop, {mk_itype(0x04, 0, 0, -1), mk_itype(0x09, 16, 16, 1)});  // spin
    REQUIRE(sys(c, 0x12, 9, kHandler, 0, 0));  // AddDmacHandler(9)
    REQUIRE(sys(c, 0x16, 9));                  // _EnableDmac(9)
    c->pc = kLoop;
    c->cycles = 100000;
    start_to_spr(c, 32);
    const u64 done = 100000 + f(32);
    // Before the completion the handler has not run.
    while (c->cycles + 8 < done) ps2::interp_step(c);
    CHECK(mem_read32(c, kCounter) == 0);
    ps2::interp_run(c, 200);
    CHECK(mem_read32(c, kCounter) == 1);
    CHECK(ps2::kernel_handlers_run() == 1);
    CHECK((mem_read32(c, kDStat) & (1u << 9)) == 0);  // acknowledged by the kernel
    CHECK(c->pc - kLoop < 8);                          // back in the loop
}

TEST_CASE("dmac: a masked channel's completion sets CIS but runs no handler") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    put_counting_handler(c);
    put(c, kLoop, {mk_itype(0x04, 0, 0, -1), mk_itype(0x09, 16, 16, 1)});
    REQUIRE(sys(c, 0x12, 9, kHandler, 0, 0));  // handler, but _EnableDmac never called
    c->pc = kLoop;
    start_to_spr(c, 4);
    ps2::interp_run(c, 200);
    CHECK(mem_read32(c, kCounter) == 0);
    CHECK((mem_read32(c, kDStat) & (1u << 9)) != 0);
}

TEST_CASE("dmac: ResetEE(INIT_DMAC) stops channels and clears their registers and CIS bits") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    start_to_spr(c, 1);
    c->cycles += f(1);
    start_to_spr(c, 4);
    REQUIRE(sys(c, 0x01, 0x01));  // ResetEE(INIT_DMAC)
    CHECK(static_cast<s32>(c->gpr[2].w[0]) == 0);
    CHECK(mem_read32(c, kD9 + kChcr) == 0);
    CHECK(mem_read32(c, kD9 + kMadr) == 0);
    CHECK((mem_read32(c, kDStat) & 0x3FFu) == 0);
    CHECK(dmac::next_event() == ~0ull);
}

// ----------------------------------------------------------------------------- kintr.elf
TEST_CASE("kintr.elf runs to its end and prints kintr.expected (phase 3: toSPR completion interrupt)") {
    const auto dir = RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "samples";
    const IngestResult r = ingest(dir / "kintr.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    std::ifstream in(dir / "kintr.expected", std::ios::binary);
    REQUIRE(in);
    std::stringstream expected;
    expected << in.rdbuf();
    Guest g;
    Ctx* c = g.ctx;
    for (const Segment& seg : r.image.segments) {
        const u32 phys = seg.vaddr & kPhysMask;
        REQUIRE(phys + seg.memsz <= kRamSize);
        if (seg.filesz) std::memcpy(c->ram + phys, seg.bytes.data(), seg.filesz);
    }
    c->pc = r.image.entry;
    c->gpr[29].d[0] = 0x02000000u - 16;  // main_stub's initial $sp
    ps2::events_set_frame_limit(600);     // a safety net only: the program returns long before
    ps2::interp_run(c, 200000000);
    ps2::mmio_flush(c);
    CHECK(c->exited);
    CHECK(c->exit_code == 0);
    CHECK(ps2::events_frame_limit() == 600);
    CHECK(c->cycles < ps2::clock::vblank_start_cycle(600));
    CHECK(g_out == expected.str());
}
