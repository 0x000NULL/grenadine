// M3.5c: GS interrupts from HSINT/VSINT (IMR masking), per-mode video timing (SetGsCrt -> the
// clock), and GS busy time (a GIF transfer completes after the drawing it delivered).
// Expectations are written from the standards' rates (59.94 / 50 / 60 / 75 Hz, line counts) and
// ps2tek's CSR/IMR description, independently of the code.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include "ps2/clock.h"
#include "ps2/dmac.h"
#include "ps2/gs.h"
#include "ps2/gs/display.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/timer.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"

using namespace recomp;
using namespace recomp::rt;
namespace clk = ps2::clock;
namespace gs = ps2::gs;
namespace hw = ps2::hw;

namespace {

constexpr u32 kCsr = 0x12001000u, kImr = 0x12001010u, kSmode2 = 0x12000020u;
constexpr u32 kIStat = 0x1000F000u;
constexpr u32 kD2 = 0x1000A000u;
constexpr u32 kSrc = 0x00400000u;
constexpr u64 kHsmsk = 1u << 10, kVsmsk = 1u << 11;

struct Guest {
    Ctx* ctx = ctx_create();
    Guest() {
        ps2::kernel_reset();  // also back to NTSC
        ps2::mmio_set_sio_sink([](const char*, std::size_t) {});
    }
    ~Guest() {
        ps2::kernel_reset();
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

bool gs_irq() { return (hw::intc_stat() & 1u) != 0; }

}  // namespace

// ---------------------------------------------------------------------------- interrupts
TEST_CASE("gs: VSINT raises the GS interrupt only when unmasked in IMR (once per bit, next field)") {
    Guest g;
    Ctx* c = g.ctx;
    mem_write64(c, kImr, 0xFF00);  // init_scr: everything masked
    c->cycles = clk::vblank_start_cycle(1);
    hw::sync(c->cycles);
    CHECK((mem_read64(c, kCsr) & gs::kCsrVsint) != 0);  // the bit is set...
    CHECK_FALSE(gs_irq());                              // ...but masked: no interrupt
    CHECK(gs::irq_next_cycle() == clk::kNever);
    mem_write64(c, kCsr, gs::kCsrVsint);  // acknowledge
    mem_write64(c, kImr, 0xFF00 & ~kVsmsk);
    CHECK(c->next_event == 0);  // a mask change forces a look at the next safe point
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::vblank_start_cycle(2));
    CHECK(hw::next_event() <= clk::vblank_start_cycle(2));
    hw::sync(clk::vblank_start_cycle(2) - 1);
    CHECK_FALSE(gs_irq());
    hw::sync(clk::vblank_start_cycle(2));
    CHECK(gs_irq());
    // The bit is still set (not acknowledged): the line does not fire again.
    hw::intc_ack(hw::kIntcGs);
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::kNever);
    hw::sync(clk::vblank_start_cycle(5));
    CHECK_FALSE(gs_irq());
    // Acknowledged: the next field fires.
    c->cycles = clk::vblank_start_cycle(5);
    mem_write64(c, kCsr, gs::kCsrVsint);
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::vblank_start_cycle(6));
}

TEST_CASE("gs: a VSINT/HSINT set while masked raises the line when the mask is lifted (level behind the INTC latch)") {
    Guest g;
    Ctx* c = g.ctx;
    CHECK(mem_read64(c, kImr) == 0xFF00);  // reset: everything masked
    c->cycles = clk::vblank_start_cycle(2) + 100;
    hw::sync(c->cycles);
    CHECK_FALSE(gs_irq());
    CHECK((mem_read64(c, kCsr) & gs::kCsrVsint) != 0);
    mem_write64(c, kImr, 0xFF00 & ~kVsmsk);  // the bit is set: the line rises now
    CHECK(gs_irq());
    hw::intc_ack(hw::kIntcGs);
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::kNever);  // pending, raised: nothing more until cleared
    mem_write64(c, kImr, 0xFF00 & ~kHsmsk);  // HSINT is set too (not cleared since reset)
    CHECK(gs_irq());
    // GsPutIMR does the same (the kernel passes the cycle).
    hw::intc_ack(hw::kIntcGs);
    mem_write64(c, kCsr, gs::kCsrHsint | gs::kCsrVsint);
    mem_write64(c, kImr, 0xFF00);
    c->cycles = clk::vblank_start_cycle(5) + 100;
    hw::sync(c->cycles);
    CHECK_FALSE(gs_irq());
    gs::set_imr(0xFF00 & ~kVsmsk, c->cycles);
    CHECK(gs_irq());
}

TEST_CASE("gs: HSINT is one scanline of the field counted from the VBLANK start, raised when unmasked") {
    Guest g;
    Ctx* c = g.ctx;
    mem_write64(c, kImr, 0xFF00 & ~kHsmsk);
    // 262 scanline events per NTSC field, all before the next VBLANK start; the 263rd is line 1
    // of field 1.
    CHECK(clk::lines_per_field() == 262);
    CHECK(clk::gs_hsints(clk::vblank_start_cycle(1) - 1) == 262);
    CHECK(clk::gs_hsints(clk::vblank_start_cycle(1)) == 262);
    CHECK(clk::gs_hsint_cycle(1) == clk::hline_cycle(1));
    CHECK(clk::gs_hsint_cycle(263) == clk::vblank_start_cycle(1) + clk::hline_cycle(1));
    CHECK(clk::gs_hsints(clk::gs_hsint_cycle(263) - 1) == 262);
    CHECK(clk::gs_hsints(clk::gs_hsint_cycle(263)) == 263);
    // Raised at the line, once, until the guest clears the bit.
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::hline_cycle(1));
    hw::sync(clk::hline_cycle(1) - 1);
    CHECK_FALSE(gs_irq());
    hw::sync(clk::hline_cycle(1));
    CHECK(gs_irq());
    hw::intc_ack(hw::kIntcGs);
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::kNever);
    c->cycles = clk::hline_cycle(3) + 5;
    mem_write64(c, kCsr, gs::kCsrHsint);  // gsKit's handler: *GS_CSR = 4
    CHECK((mem_read64(c, kCsr) & gs::kCsrHsint) == 0);
    CHECK(hw::next_line_event(hw::kIntcGs) == clk::hline_cycle(4));
    // VSINT stays masked: only the HSINT line is scheduled.
    c->cycles = clk::hline_cycle(4);
    hw::sync(c->cycles);
    CHECK(gs_irq());
}

// ------------------------------------------------------------------------ video modes
TEST_CASE("clock: VBLANK rate and line count per SetGsCrt mode") {
    SUBCASE("PAL: 50 Hz, 625 half-line pairs") {
        clk::reset();
        clk::set_video_mode(0, 0x03);
        CHECK(clk::vblank_start_cycle(50) == clk::kEeHz);  // 50 fields = 1 s
        CHECK(clk::hlines(clk::vblank_start_cycle(2)) == 625);
        CHECK(clk::lines_per_field() == 312);
    }
    SUBCASE("480p: 59.94 Hz frames of 525 lines") {
        clk::reset();
        clk::set_video_mode(0, 0x50);
        CHECK(clk::vblank_start_cycle(60000) == clk::kEeHz * 1001);
        CHECK(clk::hlines(clk::vblank_start_cycle(1)) == 525);
        CHECK(clk::lines_per_field() == 524);
    }
    SUBCASE("720p: 750 lines") {
        clk::reset();
        clk::set_video_mode(0, 0x52);
        CHECK(clk::vblank_start_cycle(60000) == clk::kEeHz * 1001);
        CHECK(clk::hlines(clk::vblank_start_cycle(1)) == 750);
    }
    SUBCASE("1080i: 562.5 lines per field") {
        clk::reset();
        clk::set_video_mode(0, 0x51);
        CHECK(clk::hlines(clk::vblank_start_cycle(2)) == 1125);
        CHECK(clk::lines_per_field() == 562);
    }
    SUBCASE("VGA 640x480@75: 75 Hz") {
        clk::reset();
        clk::set_video_mode(0, 0x1C);
        CHECK(clk::vblank_start_cycle(75) == clk::kEeHz);
    }
    SUBCASE("every table mode: a field's VBLANK end follows its start") {
        for (u32 code : {0x02u, 0x03u, 0x1Au, 0x1Bu, 0x1Cu, 0x1Du, 0x2Au, 0x2Bu, 0x2Cu, 0x2Du, 0x2Eu, 0x3Bu,
                         0x3Cu, 0x3Du, 0x3Eu, 0x4Au, 0x4Bu, 0x50u, 0x51u, 0x52u, 0x53u}) {
            clk::reset();
            clk::set_video_mode(0, code);
            CHECK(clk::video_mode_code() == code);
            CHECK(clk::vblank_end_cycle(3) > clk::vblank_start_cycle(3));
            CHECK(clk::vblank_end_cycle(3) < clk::vblank_start_cycle(4));
            CHECK(clk::vblank_ends(clk::vblank_end_cycle(3)) == 3);
            CHECK(clk::gs_hsints(clk::vblank_start_cycle(3)) == 3 * clk::lines_per_field());
        }
    }
    clk::reset();
}

TEST_CASE("clock: a mode switch starts a new segment; counts stay monotonic, the past stays exact, same timing is a no-op") {
    clk::reset();
    const u64 at = clk::vblank_start_cycle(3) + 1000;
    const u64 old4 = clk::vblank_start_cycle(4);
    clk::set_video_mode(at, 0x02);  // already NTSC: nothing changes
    CHECK(clk::vblank_start_cycle(4) == old4);
    const u64 h = clk::hlines(at), e = clk::vblank_ends(at), s = clk::gs_hsints(at);
    clk::set_video_mode(at, 0x03);  // PAL
    CHECK(clk::vblank_starts(at) == 3);
    CHECK(clk::vblank_starts(at - 1) == 3);
    CHECK(clk::vblank_starts(clk::vblank_start_cycle(2)) == 2);  // a past cycle is still answered
    CHECK(clk::vblank_start_cycle(2) == 2 * 24600576u / 5 + 1);  // ceil(9840230.4)
    CHECK(clk::vblank_start_cycle(4) == at + clk::kEeHz / 50);   // PAL field after the switch
    CHECK(clk::hlines(at) == h);
    CHECK(clk::vblank_ends(at) == e);
    CHECK(clk::gs_hsints(at) == s);
    CHECK(clk::hline_cycle(h + 1) == at + clk::mul_div_ceil(1, 2 * clk::kEeHz / 50, 625));
    CHECK(clk::vblank_starts(clk::vblank_start_cycle(10)) == 10);
    // An unknown code keeps the timing (and reports NTSC).
    clk::set_video_mode(clk::vblank_start_cycle(10), 0x77);
    CHECK(clk::video_mode_code() == 0x02);
    clk::reset();
}

TEST_CASE("kernel: SetGsCrt sets SMODE2 INT/FFMD and the mode; the CRT size follows the mode") {
    Guest g;
    Ctx* c = g.ctx;
    CHECK(clk::video_mode_code() == 0x02);
    gs::set_crt(0, 1, 0x03, 0);
    CHECK(mem_read64(c, kSmode2) == 1);
    CHECK(gs::display_frame().width == 640);
    CHECK(gs::display_frame().height == 512);
    gs::set_crt(10, 1, 0x50, 1);
    CHECK(mem_read64(c, kSmode2) == 3);
    CHECK(gs::display_frame().width == 720);
    CHECK(gs::display_frame().height == 480);
    gs::set_crt(20, 1, 0x52, 0);  // Play! has no entry for 720p: the NTSC size
    CHECK(gs::display_frame().width == 640);
    CHECK(gs::display_frame().height == 448);
}

// ------------------------------------------------------------------------- GS busy time
namespace {

/// A GIF packet: one flat 640x448 sprite and FINISH, written as A+D qwords at kSrc.
/// 8 qwords: tag, FRAME_1, SCISSOR_1, PRIM, RGBAQ, XYZ2, XYZ2, FINISH.
void put_sprite_packet(Ctx* c, u32 at, bool draw) {
    const u32 n = draw ? 7 : 1;
    mem_write64(c, at, n | (1ull << 15) | (1ull << 60));  // NLOOP n, EOP, PACKED, NREG 1
    mem_write64(c, at + 8, 0xE);
    u32 q = at + 16;
    auto ad = [&](u64 data, u64 reg) {
        mem_write64(c, q, data);
        mem_write64(c, q + 8, reg);
        q += 16;
    };
    if (draw) {
        ad(0 | (10ull << 16), 0x4C);                          // FRAME_1: FBP 0, FBW 10, PSM CT32
        ad(639ull << 16 | (447ull << 48), 0x40);              // SCISSOR_1 0..639 x 0..447
        ad(6, 0x00);                                          // PRIM sprite
        ad(0x80808080ull, 0x01);                              // RGBAQ
        ad(0, 0x05);                                          // XYZ2 (0, 0)
        ad((640ull << 4) | ((448ull << 4) << 16), 0x05);      // XYZ2 (640, 448): the kick
    }
    ad(1, 0x61);  // FINISH
}

void send(Ctx* c, u32 qwc) {
    mem_write32(c, kD2 + 0x20, qwc);
    mem_write32(c, kD2 + 0x10, kSrc);
    mem_write32(c, kD2 + 0x00, 0x101);  // STR, DIR
}

}  // namespace

TEST_CASE("gs: FINISH and the GIF DMA completion lag the drawing they follow") {
    Guest g;
    Ctx* c = g.ctx;
    mem_write64(c, kImr, 0xFF00);  // everything masked: no GS interrupt
    put_sprite_packet(c, kSrc, true);
    c->cycles = 3000;
    send(c, 8);
    // 640 x 448 = 286720 pixels at 8 per EE cycle + 16 cycles of primitive setup.
    const u64 busy = 3000 + 16 + 286720 / 8;
    CHECK(gs::busy_until() == busy);
    CHECK(ps2::dmac::transfer_cycles(8) == 32);  // without the GS the DMA would be done at 3032
    c->cycles = 3032;
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) == 0);
    CHECK((mem_read32(c, kD2) & 0x100u) != 0);  // still running: the GIF FIFO is back-pressured
    c->cycles = busy - 1;
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) == 0);
    CHECK((mem_read32(c, kD2) & 0x100u) != 0);
    c->cycles = busy;
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) != 0);
    CHECK((mem_read32(c, kD2) & 0x100u) == 0);
    CHECK((mem_read32(c, kIStat) & 1u) == 0);  // masked
}

TEST_CASE("gs: a later FINISH-only packet completes after the earlier drawing, not before") {
    Guest g;
    Ctx* c = g.ctx;
    put_sprite_packet(c, kSrc, true);
    c->cycles = 3000;
    send(c, 8);
    const u64 busy = gs::busy_until();
    mem_write32(c, kD2, mem_read32(c, kD2) & ~0x100u);  // CHCR write while running is ignored
    put_sprite_packet(c, kSrc + 0x1000, false);
    c->cycles = busy;
    CHECK((mem_read32(c, kD2) & 0x100u) == 0);
    mem_write32(c, kCsr, gs::kCsrFinish);
    mem_write32(c, kD2 + 0x20, 2);
    mem_write32(c, kD2 + 0x10, kSrc + 0x1000);
    mem_write32(c, kD2 + 0x00, 0x101);
    // GS idle again: the small packet costs only the DMA time.
    CHECK(gs::busy_until() == busy);
    c->cycles = busy + ps2::dmac::transfer_cycles(2) - 1;
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) == 0);
    c->cycles = busy + ps2::dmac::transfer_cycles(2);
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) != 0);
}
