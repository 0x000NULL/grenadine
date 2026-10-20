// M2.2: the virtual clock (ps2/clock.h), TIMER0-3 and INTC (ps2/timer.h), GS CSR (ps2/gs.h),
// safe-point delivery (ps2/events.h) in the interpreter and at a translated back-edge, the idle
// clock advance, kernel alarms and the --frames stop. Expectations are written from ps2tek's
// register descriptions and the rules DECISIONS #20 states, independently of the code.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "ingest/ingest.h"

#include "ps2/clock.h"
#include "ps2/events.h"
#include "ps2/gs.h"
#include "ps2/interp.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/timer.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/gen_support.h"
#include "recomp/mem.h"
#include "recomp/trace.h"
#include "support/asm.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::rt;
namespace clk = ps2::clock;
namespace hw = ps2::hw;
using test::mk_itype;
using test::mk_rtype;

namespace {

constexpr u32 kT0Count = 0x10000000u, kT0Mode = 0x10000010u, kT0Comp = 0x10000020u;
constexpr u32 kT2Count = 0x10001000u, kT2Mode = 0x10001010u;
constexpr u32 kT3Count = 0x10001800u, kT3Mode = 0x10001810u;
constexpr u32 kIStat = 0x1000F000u, kIMask = 0x1000F010u;
constexpr u32 kCsr = 0x12001000u;
constexpr u32 kCue = 1u << 7, kCmpe = 1u << 8, kOvfe = 1u << 9, kEquf = 1u << 10, kOvff = 1u << 11;
constexpr u32 kZret = 1u << 6;

constexpr u32 kRoot = 0x00100F00u;
constexpr u32 kCallPc = 0x00100800u;
constexpr u32 kLoop = 0x00100000u;
constexpr u32 kHandler = 0x00300000u;
constexpr u32 kCounter = 0x00200000u;  // the handler increments this word

struct Guest {
    Ctx* ctx = ctx_create();
    Guest() {
        ps2::kernel_reset();
        ps2::mmio_set_sio_sink([](const char*, std::size_t) {});
    }
    ~Guest() {
        ps2::kernel_reset();
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

bool sys(Ctx* ctx, s32 num, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0, u32 pc = kCallPc) {
    ctx->pc = pc;
    ctx->gpr[3].d[0] = static_cast<u64>(static_cast<s64>(num));
    ctx->gpr[4].d[0] = a0;
    ctx->gpr[5].d[0] = a1;
    ctx->gpr[6].d[0] = a2;
    ctx->gpr[7].d[0] = a3;
    return ps2::kernel_syscall(ctx);
}
s32 v0(const Ctx* ctx) { return static_cast<s32>(ctx->gpr[2].w[0]); }

void setup_main(Ctx* ctx) {
    REQUIRE(sys(ctx, 0x3C, 0x00150000u, 0x01000000u, 0x10000u, 0, kRoot));  // SetupThread
    ctx->gpr[29].d[0] = ctx->gpr[2].d[0];
    ctx->gpr[28].d[0] = 0x00150000u;
}

void put(Ctx* ctx, u32 at, const std::vector<u32>& words) {
    for (u32 i = 0; i < words.size(); ++i) mem_write32(ctx, at + 4 * i, words[i]);
}

/// `loop: beq zero, zero, loop ; addiu s0, s0, 1` at kLoop (2 cycles per unit).
void put_spin_loop(Ctx* ctx) {
    put(ctx, kLoop, {mk_itype(0x04, 0, 0, -1), mk_itype(0x09, 16, 16, 1)});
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

/// A guest with a running main thread, the counting handler on INTC VBLANK start (enabled)
/// and the spin loop at pc.
void vblank_guest(Ctx* c) {
    setup_main(c);
    put_counting_handler(c);
    put_spin_loop(c);
    REQUIRE(sys(c, 0x10, hw::kIntcVblankStart, kHandler, 0, 0));  // AddIntcHandler
    REQUIRE(sys(c, 0x14, hw::kIntcVblankStart));                   // _EnableIntc
    c->pc = kLoop;
}

}  // namespace

// ----------------------------------------------------------------------------- clock
TEST_CASE("clock: 59.94 Hz fields and 262.5 lines per field as exact rationals") {
    // 5 fields = 24600576 EE cycles exactly (294912000 * 1001 / 60000 * 5).
    CHECK(clk::vblank_start_cycle(5) == 24600576u);
    CHECK(clk::vblank_start_cycle(1) == 4920116u);  // ceil(4920115.2)
    CHECK(clk::vblank_starts(4920115u) == 0);
    CHECK(clk::vblank_starts(4920116u) == 1);
    // 600 fields ~ 10.01 s of EE time.
    CHECK(clk::vblank_start_cycle(600) == 2952069120u);
    // 525 lines per two fields.
    CHECK(clk::hlines(clk::vblank_start_cycle(2)) == 525u);
    // A line is 18743.3 EE cycles (9371.6 BUSCLK).
    CHECK(clk::hline_cycle(1) == 18744u);
    CHECK(clk::hline_cycle(3) == 56230u);  // ceil(3 * 18743.29...)
    // VBLANK end = 22 lines after the start.
    CHECK(clk::vblank_end_cycle(1) == clk::hline_cycle(0) + clk::mul_div_ceil(525 + 44, clk::kHalfLineNum, clk::kLineDen));
    CHECK(clk::vblank_end_cycle(1) > clk::vblank_start_cycle(1));
    CHECK(clk::vblank_ends(clk::vblank_end_cycle(1) - 1) == 0);
    CHECK(clk::vblank_ends(clk::vblank_end_cycle(1)) == 1);
    // Far cycles do not overflow.
    CHECK(clk::vblank_starts(~0ull) == clk::mul_div_floor(~0ull, 5, 24600576));
}

// ---------------------------------------------------------------------- counter model
TEST_CASE("timer: the 16-bit counter model (compare, overflow, ZRET)") {
    using hw::counter_advance;
    using hw::counter_distance;
    // Free-running: compare when it becomes COMP, overflow on FFFF -> 0.
    CHECK(counter_distance(0, 100, false, false) == 100);
    CHECK(counter_distance(100, 100, false, false) == 0x10000);  // must come round again
    CHECK(counter_distance(0xFFF0, 0, false, true) == 0x10);
    auto s = counter_advance(0, 100, false, 99);
    CHECK(s.count == 99);
    CHECK_FALSE(s.compare);
    s = counter_advance(0, 100, false, 100);
    CHECK(s.count == 100);
    CHECK(s.compare);
    CHECK_FALSE(s.overflow);
    s = counter_advance(0xFFF0, 5, false, 0x20);
    CHECK(s.count == 0x10);
    CHECK(s.overflow);
    CHECK(s.compare);  // passed 5 after the wrap
    // ZRET: period COMP + 1 (0..COMP), then 0.
    s = counter_advance(0, 10, true, 10);
    CHECK(s.count == 10);
    CHECK(s.compare);
    s = counter_advance(0, 10, true, 11);
    CHECK(s.count == 0);
    s = counter_advance(0, 10, true, 11 * 1000 + 3);  // 0 at tick 11, then 10992 = 999 * 11 + 3
    CHECK(s.count == 3);
    CHECK_FALSE(s.overflow);
    CHECK(counter_distance(10, 10, true, false) == 11);
    // Synced while it shows COMP (a guest's handler clearing EQUF right after the match): the
    // next tick is 0, not COMP + 1 (which would run it up to FFFF and wrap first). clockmodes.c.
    s = counter_advance(10, 10, true, 1);
    CHECK(s.count == 0);
    CHECK_FALSE(s.compare);
    s = counter_advance(10, 10, true, 11);
    CHECK(s.count == 10);
    CHECK(s.compare);
    s = counter_advance(10, 10, true, 12);
    CHECK(s.count == 0);
    s = counter_advance(0xFFFF, 0xFFFF, true, 1);
    CHECK(s.count == 0);
    CHECK(s.overflow);
    CHECK_FALSE(s.compare);
    CHECK(counter_distance(3, 10, true, true) == clk::kNever);
    // ZRET with the counter above COMP: runs up, overflows, then reaches COMP.
    s = counter_advance(0xFFFE, 3, true, 2);
    CHECK(s.count == 0);
    CHECK(s.overflow);
    CHECK_FALSE(s.compare);
    s = counter_advance(0xFFFE, 3, true, 5);
    CHECK(s.count == 3);
    CHECK(s.compare);
    CHECK(counter_distance(0xFFFE, 3, true, false) == 5);
}

// ------------------------------------------------------------------------ registers
TEST_CASE("timer: COUNT is a function of the cycle clock for every clock source") {
    Guest g;
    Ctx* c = g.ctx;
    c->cycles = 1000;
    mem_write32(c, kT0Count, 0);
    mem_write32(c, kT0Mode, kCue | 0);  // BUSCLK = EE / 2
    c->cycles = 1000 + 2 * 77;
    CHECK(mem_read32(c, kT0Count) == 77u);
    // BUSCLK / 256 on T2: 512 EE cycles per tick.
    c->cycles = 0x10000;  // 128 ticks of /256 already elapsed, but the count starts at the write
    mem_write32(c, kT2Count, 5);
    mem_write32(c, kT2Mode, kCue | 2);
    c->cycles += 512 * 10;
    CHECK(mem_read32(c, kT2Count) == 15u);
    c->cycles += 511;
    CHECK(mem_read32(c, kT2Count) == 15u);
    // HBLANK on T3.
    c->cycles = clk::hline_cycle(40);
    mem_write32(c, kT3Count, 0);
    mem_write32(c, kT3Mode, kCue | 3);
    c->cycles = clk::hline_cycle(47) - 1;
    CHECK(mem_read32(c, kT3Count) == 6u);
    c->cycles = clk::hline_cycle(47);
    CHECK(mem_read32(c, kT3Count) == 7u);
    // Without CUE nothing counts.
    mem_write32(c, kT3Mode, 3);
    c->cycles += 10 * clk::hline_cycle(1);
    CHECK(mem_read32(c, kT3Count) == 7u);
    CHECK(mem_read32(c, kT3Mode) == 3u);
}

TEST_CASE("timer: compare/overflow flags are edge-triggered, write-1-to-clear, and raise INTC") {
    Guest g;
    Ctx* c = g.ctx;
    c->cycles = 0;
    mem_write32(c, kT0Comp, 100);
    mem_write32(c, kT0Count, 0);
    mem_write32(c, kT0Mode, kCue | kCmpe);
    c->cycles = 2 * 99;
    CHECK((mem_read32(c, kT0Mode) & kEquf) == 0);
    CHECK((mem_read32(c, kIStat) & (1u << 9)) == 0);
    CHECK(hw::next_line_event(9) == 200u);
    c->cycles = 200;
    CHECK((mem_read32(c, kT0Mode) & kEquf) != 0);
    CHECK((mem_read32(c, kIStat) & (1u << 9)) != 0);
    // I_STAT is write-1-to-clear; EQUF stays set, so the next match raises nothing (no edge).
    mem_write32(c, kIStat, 1u << 9);
    CHECK((mem_read32(c, kIStat) & (1u << 9)) == 0);
    c->cycles = 200 + 2 * 0x10000;
    CHECK((mem_read32(c, kIStat) & (1u << 9)) == 0);
    CHECK(hw::next_line_event(9) == clk::kNever);
    // Writing 1 to EQUF clears it (other mode bits written as given); the next match raises.
    mem_write32(c, kT0Mode, kCue | kCmpe | kEquf);
    CHECK((mem_read32(c, kT0Mode) & kEquf) == 0);
    c->cycles += 2 * 0x10000;
    CHECK((mem_read32(c, kIStat) & (1u << 9)) != 0);
    // Writing 0 to a set flag keeps it.
    mem_write32(c, kT0Mode, kCue | kCmpe);
    CHECK((mem_read32(c, kT0Mode) & kEquf) != 0);
    // Overflow with OVFE.
    mem_write32(c, kIStat, 0xFFFFu);
    mem_write32(c, kT0Count, 0xFFF0);
    mem_write32(c, kT0Mode, kCue | kOvfe | kEquf);
    c->cycles += 2 * 15;
    CHECK((mem_read32(c, kT0Mode) & kOvff) == 0);
    c->cycles += 2;
    CHECK((mem_read32(c, kT0Mode) & kOvff) != 0);
    CHECK(mem_read32(c, kT0Count) == 0u);
    CHECK((mem_read32(c, kIStat) & (1u << 9)) != 0);
    // A flag whose enable is clear is never set.
    mem_write32(c, kT0Mode, kCue | kOvff);  // clear OVFF, no enables
    c->cycles += 2 * 0x20000;
    CHECK((mem_read32(c, kT0Mode) & (kEquf | kOvff)) == 0);
    // ZRET through the registers.
    mem_write32(c, kT0Comp, 9);
    mem_write32(c, kT0Count, 0);
    mem_write32(c, kT0Mode, kCue | kZret);
    c->cycles += 2 * 25;  // 25 ticks, period 10
    CHECK(mem_read32(c, kT0Count) == 5u);  // 9 at tick 9, 0 at 10, 9 at 19, 0 at 20, 5 at 25
}

TEST_CASE("intc: I_MASK is write-1-to-reverse, I_STAT write-1-to-clear; VBLANK start/end raise lines 2/3") {
    Guest g;
    Ctx* c = g.ctx;
    c->next_event = 777;
    mem_write32(c, kIMask, 0x4);
    CHECK(mem_read32(c, kIMask) == 0x4u);
    mem_write32(c, kIMask, 0xC);
    CHECK(mem_read32(c, kIMask) == 0x8u);
    CHECK(c->next_event == 0);  // an I_MASK write forces a look at the next safe point
    c->cycles = clk::vblank_start_cycle(1) - 1;
    CHECK(mem_read32(c, kIStat) == 0u);
    c->cycles += 1;
    CHECK(mem_read32(c, kIStat) == 0x4u);
    c->cycles = clk::vblank_end_cycle(1);
    CHECK(mem_read32(c, kIStat) == 0xCu);
    mem_write32(c, kIStat, 0x4);
    CHECK(mem_read32(c, kIStat) == 0x8u);
    CHECK(hw::next_line_event(hw::kIntcVblankStart) == clk::vblank_start_cycle(2));
    CHECK(hw::next_line_event(hw::kIntcVblankEnd) == clk::vblank_end_cycle(2));
}

TEST_CASE("gs: CSR VSINT/HSINT follow the clock, clear on write 1; FIELD flips every field") {
    Guest g;
    Ctx* c = g.ctx;
    c->cycles = 0;
    CHECK((mem_read64(c, kCsr) & (ps2::gs::kCsrVsint | ps2::gs::kCsrHsint | ps2::gs::kCsrField)) == 0);
    c->cycles = clk::hline_cycle(1);
    CHECK((mem_read64(c, kCsr) & ps2::gs::kCsrHsint) != 0);
    mem_write64(c, kCsr, ps2::gs::kCsrHsint);
    CHECK((mem_read64(c, kCsr) & ps2::gs::kCsrHsint) == 0);
    c->cycles = clk::vblank_start_cycle(1);
    u64 csr = mem_read64(c, kCsr);
    CHECK((csr & ps2::gs::kCsrVsint) != 0);
    CHECK((csr & ps2::gs::kCsrField) != 0);
    // graph_wait_vsync's idiom: write back what was read (clears the set event bits).
    mem_write64(c, kCsr, csr);
    CHECK((mem_read64(c, kCsr) & ps2::gs::kCsrVsint) == 0);
    c->cycles = clk::vblank_start_cycle(2) - 1;
    CHECK((mem_read64(c, kCsr) & ps2::gs::kCsrVsint) == 0);
    c->cycles += 1;
    csr = mem_read64(c, kCsr);
    CHECK((csr & ps2::gs::kCsrVsint) != 0);
    CHECK((csr & ps2::gs::kCsrField) == 0);
    // Other privileged registers are storage; IMR is shared with GsPutIMR/GsGetIMR.
    mem_write64(c, 0x12000070u, 0x0123456789ABCDEFull);  // DISPFB1
    CHECK(mem_read64(c, 0x12000070u) == 0x0123456789ABCDEFull);
    setup_main(c);
    REQUIRE(sys(c, 0x71, 0x7F00));  // GsPutIMR
    CHECK(mem_read64(c, 0x12001010u) == 0x7F00u);
    REQUIRE(sys(c, 0x70));  // GsGetIMR
    CHECK(c->gpr[2].d[0] == 0x7F00u);
}

// ----------------------------------------------------------------- safe-point delivery
TEST_CASE("events: the interpreter delivers a VBLANK interrupt between units and resumes the loop") {
    Guest g;
    Ctx* c = g.ctx;
    vblank_guest(c);
    const u64 t1 = clk::vblank_start_cycle(1);
    c->cycles = t1 - 11;  // 5.5 loop units before the first VBLANK
    ps2::interp_run(c, 4);
    CHECK(mem_read32(c, kCounter) == 0u);
    CHECK(c->gpr[16].d[0] == 4u);
    // The 6th unit ends at t1 + 1: the service runs before the 7th, enters the handler.
    ps2::interp_run(c, 3);
    CHECK(c->gpr[16].d[0] == 6u);
    CHECK(c->pc != kLoop);  // inside the handler (or its trampoline)
    CHECK(ps2::kernel_handlers_run() == 1);
    CHECK(c->gpr[4].w[0] == static_cast<u32>(hw::kIntcVblankStart));  // a0 = cause
    // The handler finishes and the loop continues where it was interrupted.
    ps2::interp_run(c, 40);
    CHECK(mem_read32(c, kCounter) == 1u);
    CHECK(c->gpr[16].d[0] > 6u);
    CHECK(ps2::kernel_handlers_run() == 1);
    CHECK((c->cop0_status & (1u << 16)) != 0);  // EIE restored by the return
    CHECK(c->next_event == clk::vblank_end_cycle(1));
    CHECK((hw::intc_stat() & (1u << hw::kIntcVblankStart)) == 0);  // acknowledged
}

TEST_CASE("events: interrupts wait while EIE is clear and are taken at the next safe point after EI") {
    Guest g;
    Ctx* c = g.ctx;
    vblank_guest(c);
    c->cop0_status &= ~(1u << 16);  // DI
    c->cycles = clk::vblank_start_cycle(1) + 3;
    ps2::interp_run(c, 20);
    CHECK(ps2::kernel_handlers_run() == 0);
    CHECK((hw::intc_stat() & 0x4u) != 0);  // pending
    CHECK(c->next_event > c->cycles);      // not re-examined on every unit meanwhile
    // EI (0x42000038) in the loop's slot: taken right after that unit.
    put(c, kLoop, {mk_itype(0x04, 0, 0, -1), 0x42000038u});
    ps2::interp_run(c, 1);
    CHECK(c->next_event == 0);
    ps2::interp_run(c, 1);
    CHECK(ps2::kernel_handlers_run() == 1);
}

namespace {
/// What the emitter produces for `loop: s0 += 1; b loop` (one block, a back-edge to itself):
/// cycles at the block end, then RECOMP_POLL before the backward goto.
void fn_backedge_loop(Ctx* ctx) {
    switch (ctx->pc) {
    case 0x00100000u: goto B_00100000;
    default: RECOMP_BAD_ENTRY(ctx, 0x00100000u);
    }
B_00100000:
    {
        ctx->gpr[16].d[0] += 1;
        RECOMP_BLOCK_CYCLES(ctx, 2u);
        RECOMP_POLL(ctx, 0x00100000u);
        goto B_00100000;
    }
}
constexpr Entry kLoopEntries[] = {{0x00100000u, fn_backedge_loop}};
constexpr EntryTable kLoopTable{kLoopEntries, 1};
}  // namespace

TEST_CASE("events: a translated back-edge polls, the dispatcher delivers, --frames stops at the N-th VBLANK") {
    Guest g;
    Ctx* c = g.ctx;
    vblank_guest(c);
    Trace trace;
    c->trace = &trace;
    ps2::events_set_frame_limit(3);
    const int rc = run(c, kLoopTable, /*translate=*/true);
    c->trace = nullptr;
    CHECK(rc == 0);
    CHECK(c->exited);
    // VBLANKs 1 and 2 ran the (interpreted) handler; the 3rd stops the guest before delivery.
    CHECK(mem_read32(c, kCounter) == 2u);
    CHECK(ps2::kernel_handlers_run() == 2);
    const u64 t3 = clk::vblank_start_cycle(3);
    CHECK(c->cycles >= t3);
    CHECK(c->cycles < t3 + 2);  // polled after every 2-cycle iteration
    // The native loop ran almost all of it; the handlers were interpreted.
    CHECK(trace.cycles_total == c->cycles);
    CHECK(trace.cycles_translated > trace.cycles_total - 100);
    CHECK(trace.cycles_idle == 0);
}

TEST_CASE("events: the interpreter honours --frames at the safe point after the N-th VBLANK start") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    put_spin_loop(c);
    c->pc = kLoop;
    ps2::events_set_frame_limit(2);
    const u64 t2 = clk::vblank_start_cycle(2);
    c->cycles = t2 - 7;
    ps2::interp_run(c, 100);
    CHECK(c->exited);
    CHECK(c->exit_code == 0);
    CHECK(c->cycles == t2 + 1);  // t2 - 7 + 4 units of 2 cycles
    CHECK(c->gpr[16].d[0] == 4u);
}

// ------------------------------------------------------------------ idle and alarms
TEST_CASE("idle: a blocked guest jumps the clock to its alarm, whose callback signals it awake") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    Trace trace;
    c->trace = &trace;
    // Callback (id, target, common): iSignalSema(common); return.
    put(c, kHandler,
        {
            mk_rtype(0, 6, 0, 4, 0, 0x25),  // or    a0, a2, zero
            mk_itype(0x09, 0, 3, -0x43),    // addiu v1, zero, iSignalSema
            mk_rtype(0, 0, 0, 0, 0, 0x0C),  // syscall
            mk_rtype(0, 31, 0, 0, 0, 0x08), // jr    ra
            0,
        });
    mem_write32(c, 0x00200100u, 0);
    mem_write32(c, 0x00200104u, 1);  // max
    mem_write32(c, 0x00200108u, 0);  // init
    REQUIRE(sys(c, 0x40, 0x00200100u));
    const u32 sema = static_cast<u32>(v0(c));
    c->cycles = 5000;
    const u64 line0 = clk::hlines(5000);
    REQUIRE(sys(c, 0xFC, 100, kHandler, sema));  // SetAlarm(100 H-sync ticks)
    CHECK(v0(c) == 0);                            // first id
    CHECK(ps2::kernel_alarm_count() == 1);
    const u64 due = clk::hline_cycle(line0 + 100);
    CHECK(ps2::kernel_next_alarm_cycle() == due);
    REQUIRE(sys(c, 0x44, sema));  // WaitSema: blocks; the kernel idles to the alarm
    CHECK_FALSE(c->exited);
    CHECK(c->cycles == due);
    CHECK(trace.cycles_idle == due - 5000);
    CHECK(c->pc == kHandler);
    CHECK(c->gpr[4].w[0] == 0u);                                  // alarm id
    CHECK(c->gpr[5].w[0] == static_cast<u32>((line0 + 100) & 0xFFFF));  // 16-bit target
    CHECK(c->gpr[6].w[0] == sema);                                // common
    CHECK(ps2::kernel_alarm_count() == 0);
    ps2::interp_run(c, 6);  // or, addiu, syscall, jr+slot, trampoline addiu + syscall
    CHECK(c->pc == kCallPc + 4);
    CHECK(ps2::kernel_thread_status(1) == 0x01u);
    CHECK(ps2::events_next_wake(c) == clk::kNever);  // no handler, no alarm: nothing to wake
    c->trace = nullptr;
}

TEST_CASE("alarms: fire in target order (equal targets in set order), release returns the elapsed ticks") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    put_spin_loop(c);
    const u32 fa = 0x00300100u, fb = 0x00300200u, fc = 0x00300300u;
    for (u32 f : {fa, fb, fc}) put(c, f, {mk_rtype(0, 31, 0, 0, 0, 0x08), 0});  // jr ra; nop
    c->cycles = 0;
    REQUIRE(sys(c, 0xFC, 200, fa, 0xA));
    const s32 ida = v0(c);
    REQUIRE(sys(c, 0xFC, 100, fb, 0xB));
    const s32 idb = v0(c);
    REQUIRE(sys(c, 0xFC, 100, fc, 0xC));
    const s32 idc = v0(c);
    REQUIRE(sys(c, 0xFC, 50, fc, 0xD));
    const s32 idd = v0(c);
    CHECK(ida == 0);
    CHECK(idb == 1);
    CHECK(idc == 2);
    CHECK(idd == 3);
    c->cycles = clk::hline_cycle(30);
    REQUIRE(sys(c, 0xFE, static_cast<u32>(idd)));  // ReleaseAlarm after 30 ticks
    CHECK(v0(c) == 30);
    REQUIRE(sys(c, 0xFE, 63));  // never set
    CHECK(v0(c) == -1);
    // Nothing is due yet at the loop.
    c->pc = kLoop;
    ps2::interp_run(c, 2);
    CHECK(ps2::kernel_handlers_run() == 0);
    // At line 100: B then C in one interrupt, then back to the loop.
    c->cycles = clk::hline_cycle(100);
    c->next_event = 0;
    std::vector<u32> seen;
    // One safe point + one unit at a time; a callback is seen at its first instruction (the
    // service enters the first of a group, the trampoline return enters the next one).
    auto run_units = [&](int n) {
        for (int i = 0; i < n; ++i) {
            if (c->cycles >= c->next_event) ps2::events_service(c);
            if (c->pc == fa || c->pc == fb || c->pc == fc) seen.push_back(c->gpr[6].w[0]);
            ps2::interp_step(c);
        }
    };
    run_units(40);
    CHECK(seen == std::vector<u32>{0xB, 0xC});
    CHECK(c->pc == kLoop);
    CHECK(ps2::kernel_alarm_count() == 1);
    c->cycles = clk::hline_cycle(200);
    run_units(40);
    CHECK(seen == std::vector<u32>{0xB, 0xC, 0xA});
    CHECK(ps2::kernel_alarm_count() == 0);
    // The freed ids are reused lowest first.
    REQUIRE(sys(c, 0xFC, 10, fa, 0));
    CHECK(v0(c) == 0);
}

TEST_CASE("idle: an unmasked VBLANK line with a handler wakes an idle guest; masked or handler-less lines do not") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    put_counting_handler(c);
    REQUIRE(sys(c, 0x10, hw::kIntcVblankStart, kHandler, 0, 0));
    CHECK(ps2::events_next_wake(c) == clk::kNever);  // masked
    REQUIRE(sys(c, 0x14, hw::kIntcVblankStart));
    CHECK(ps2::events_next_wake(c) == clk::vblank_start_cycle(1));
    REQUIRE(sys(c, 0x15, hw::kIntcVblankStart));  // _DisableIntc
    REQUIRE(sys(c, 0x32));                        // SleepThread: nothing can wake it
    CHECK(c->exited);
    CHECK(c->exit_code == ps2::kExitDeadlock);
}

TEST_CASE("idle: a sleeping guest with --frames stops at the N-th VBLANK instead of deadlocking") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    ps2::events_set_frame_limit(4);
    REQUIRE(sys(c, 0x32));  // SleepThread
    CHECK(c->exited);
    CHECK(c->exit_code == 0);
    CHECK(c->cycles == clk::vblank_start_cycle(4));
}

// ------------------------------------------------------------------- kintr phases 1-2
TEST_CASE("kintr.elf: VBLANK handler + iWakeupThread and kernel alarms log 'v0 w v3 rc B A D', then phase 3's 'd'") {
    // The own test program (tests/elf/ee/kintr.c) logs to memory and prints only at the end.
    // Phases 1 and 2 are M2.2's; phase 3 (DMAC channel 9 toSPR completion interrupt) is M2.3
    // (dmac_test.cpp also runs the program to its printed end). At the end the program turns the
    // log's trailing space into a NUL, so the log is compared as a C string.
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "samples" / "kintr.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    u32 log_addr = 0, len_addr = 0;
    for (const Symbol& s : r.image.symtab) {
        if (s.name == "g_log") log_addr = s.addr;
        if (s.name == "g_len") len_addr = s.addr;
    }
    REQUIRE(log_addr != 0);
    REQUIRE(len_addr != 0);
    Guest g;
    Ctx* c = g.ctx;
    for (const Segment& seg : r.image.segments) {
        const u32 phys = seg.vaddr & kPhysMask;
        REQUIRE(phys + seg.memsz <= kRamSize);
        if (seg.filesz) std::memcpy(c->ram + phys, seg.bytes.data(), seg.filesz);
    }
    c->pc = r.image.entry;
    c->gpr[29].d[0] = 0x02000000u - 16;  // main_stub's initial $sp
    ps2::events_set_frame_limit(10);      // ~0.17 s of guest time; mostly idle
    ps2::interp_run(c, 50000000);
    CHECK(c->exited);
    CHECK(c->exit_code == 0);
    const u32 len = mem_read32(c, len_addr);
    std::string log;
    for (u32 i = 0; i < len && i < 256; ++i) log.push_back(static_cast<char>(mem_read8(c, log_addr + i)));
    CHECK(std::string(log.c_str()) == "v0 w v3 rc B A D d");
}
