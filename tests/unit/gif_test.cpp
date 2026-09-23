// M2.3: the GIF PATH3 parser (ps2/gif.h) and the GS register file / privileged events
// (ps2/gs.h). GIFtag parsing for PACKED (every descriptor format, PRE, A+D, NOP), REGLIST (odd
// padding), IMAGE, NLOOP = 0, NREG = 0, EOP, primitives split across transfers; SIGNAL/FINISH/
// LABEL -> CSR / SIGLBLID; the GS interrupt vs IMR; FINISH applied at the DMA completion cycle;
// the GIF FIFO window, GIF registers and VIF1 storage. Expectations follow ps2tek's GIF/GS
// chapters and ps2sdk's gif_tags.h/gs_gp.h encodings, written independently of the code.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>

#include "ingest/ingest.h"

#include "ps2/clock.h"
#include "ps2/dmac.h"
#include "ps2/events.h"
#include "ps2/gif.h"
#include "ps2/gs.h"
#include "ps2/interp.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/timer.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::rt;
namespace gif = ps2::gif;
namespace gs = ps2::gs;

namespace {

constexpr u32 kD2 = 0x1000A000u;
constexpr u32 kCsr = 0x12001000u, kImr = 0x12001010u, kSiglblid = 0x12001080u;
constexpr u32 kIStat = 0x1000F000u;
constexpr u32 kSrc = 0x00400000u;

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

/// ps2sdk GIF_SET_TAG(NLOOP, EOP, PRE, PRIM, FLG, NREG) (gif_tags.h).
u64 giftag(u64 nloop, u64 eop, u64 pre, u64 prim, u64 flg, u64 nreg) {
    return nloop | (eop << 15) | (pre << 46) | (prim << 47) | (flg << 58) | (nreg << 60);
}

u32 feed(u64 lo, u64 hi) { return gif::path3_qword(lo, hi); }

/// PACKED data qword from four 32-bit words (w0 = bits 0-31, ..., w3 = bits 96-127).
u32 feed4(u32 w0, u32 w1, u32 w2, u32 w3) {
    return feed(w0 | (static_cast<u64>(w1) << 32), w2 | (static_cast<u64>(w3) << 32));
}

}  // namespace

// ------------------------------------------------------------------------------- PACKED
TEST_CASE("gif: PACKED A+D writes the GS register named in bits 64-71; FINISH returns the CSR event") {
    Guest g;
    // GIFtag: NLOOP 3, EOP, PACKED, NREG 1, REGS = A+D (0xE).
    CHECK(feed(giftag(3, 1, 0, 0, 0, 1), 0xE) == 0);
    CHECK(gif::in_primitive());
    CHECK(feed(0x00000000000A0000ull, 0x4C) == 0);  // FRAME_1
    CHECK(feed(0x0000000000000140ull, 0x4E) == 0);  // ZBUF_1
    CHECK(feed(1, 0x61) == gs::kCsrFinish);         // FINISH
    CHECK_FALSE(gif::in_primitive());
    CHECK(gs::gp_read(0x4C) == 0xA0000u);
    CHECK(gs::gp_read(0x4E) == 0x140u);
    CHECK(gif::tags_seen() == 1);
    CHECK(gif::eops_seen() == 1);
    // Writes return events; the CSR itself only changes when the caller applies them.
    CHECK((gs::csr_read(0) & gs::kCsrFinish) == 0);
}

TEST_CASE("gif: PACKED descriptor formats (PRIM, RGBAQ + Q from ST, ST, UV, XYZF2/XYZ2 + ADC, TEX0, FOG, NOP)") {
    Guest g;
    // REGS nibbles (low first): ST(2) RGBAQ(1) UV(3) XYZF2(4) XYZ2(5) XYZ2(5, ADC) TEX0_1(6) FOG(A)
    // NOP(F) PRIM(0) -> NREG 10.
    const u64 regs = 0x2ull | (0x1ull << 4) | (0x3ull << 8) | (0x4ull << 12) | (0x5ull << 16) | (0x5ull << 20) |
                     (0x6ull << 24) | (0xAull << 28) | (0xFull << 32) | (0x0ull << 36);
    feed(giftag(1, 1, 0, 0, 0, 10), regs);
    feed4(0x3F800000u, 0x40000000u, 0x3F000000u, 0xFFFFFFFFu);  // ST: S=1.0 T=2.0 Q=0.5
    CHECK(gs::gp_read(gs::kRegSt) == 0x400000003F800000ull);
    CHECK(gs::packed_q() == 0x3F000000u);
    feed4(0x112, 0x134, 0x156, 0x178);                          // RGBAQ: only low bytes
    CHECK(gs::gp_read(gs::kRegRgbaq) == 0x3F00000078563412ull);
    feed4(0xFFFF1234u, 0xFFFF2345u, 0, 0);                      // UV: 14 bits each
    CHECK(gs::gp_read(gs::kRegUv) == ((0x2345ull & 0x3FFF) << 16 | (0x1234 & 0x3FFF)));
    const u64 kicks = gs::vertex_kicks();
    feed4(0x8000, 0x9000, 0xFBCDEF0Fu, 0x5Au << 4);            // XYZF2: Z = bits 68-91, F = 100-107
    CHECK(gs::gp_read(gs::kRegXyzf2) == (0x8000ull | (0x9000ull << 16) | (0xBCDEF0ull << 32) | (0x5Aull << 56)));
    CHECK(gs::vertex_kicks() == kicks + 1);
    feed4(0x100, 0x200, 0x12345678u, 0);                        // XYZ2: Z = bits 64-95
    CHECK(gs::gp_read(gs::kRegXyz2) == (0x100ull | (0x200ull << 16) | (0x12345678ull << 32)));
    CHECK(gs::vertex_kicks() == kicks + 2);
    feed4(0x300, 0x400, 7, 1u << 15);                           // XYZ2 with ADC -> XYZ3, no kick
    CHECK(gs::gp_read(gs::kRegXyz3) == (0x300ull | (0x400ull << 16) | (7ull << 32)));
    CHECK(gs::vertex_kicks() == kicks + 2);
    feed(0x0123456789ABCDEFull, 0xFFFFFFFFFFFFFFFFull);         // TEX0_1: low 64 bits
    CHECK(gs::gp_read(gs::kRegTex0_1) == 0x0123456789ABCDEFull);
    feed4(0, 0, 0, 0xC3u << 4);                                 // FOG: F = bits 100-107
    CHECK(gs::gp_read(gs::kRegFog) == (0xC3ull << 56));
    feed4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);  // NOP: nothing
    feed4(0xFFFFF806u, 0, 0, 0);                                // PRIM: bits 0-10
    CHECK(gs::gp_read(gs::kRegPrim) == 0x006u);
    CHECK_FALSE(gif::in_primitive());
}

TEST_CASE("gif: PRE writes the tag's PRIM field (PACKED); NREG 0 means 16; NLOOP loops over REGS") {
    Guest g;
    feed(giftag(2, 0, 1, 0x155, 0, 1), 0xE);  // PRE, PRIM 0x155, NLOOP 2 of A+D
    CHECK(gs::gp_read(gs::kRegPrim) == 0x155u);
    feed(0x11, 0x4C);
    CHECK(gif::in_primitive());
    feed(0x22, 0x4D);
    CHECK_FALSE(gif::in_primitive());
    CHECK(gs::gp_read(0x4D) == 0x22u);
    // NREG 0 = 16 descriptors (all A+D) per loop.
    feed(giftag(1, 0, 0, 0, 0, 0), 0xEEEEEEEEEEEEEEEEull);
    for (int i = 0; i < 15; ++i) {
        feed(static_cast<u64>(i), 0x40);  // SCISSOR_1
        CHECK(gif::in_primitive());
    }
    feed(99, 0x40);
    CHECK_FALSE(gif::in_primitive());
    CHECK(gs::gp_read(0x40) == 99u);
}

TEST_CASE("gif: NLOOP 0 carries only EOP; the next qword is a tag") {
    Guest g;
    feed(giftag(0, 1, 0, 0, 0, 1), 0xE);
    CHECK_FALSE(gif::in_primitive());
    CHECK(gif::eops_seen() == 1);
    feed(giftag(1, 0, 0, 0, 0, 1), 0xE);
    CHECK(gif::tags_seen() == 2);
    feed(5, 0x4C);
    CHECK(gs::gp_read(0x4C) == 5u);
}

// ------------------------------------------------------------------------------ REGLIST
TEST_CASE("gif: REGLIST writes 64 bits per descriptor; odd NREG*NLOOP pads the last qword; A+D/NOP output nothing") {
    Guest g;
    // NREG 3 (PRIM, RGBAQ, XYZ2), NLOOP 1: three doublewords, the fourth is padding.
    feed(giftag(1, 1, 0, 0, 1, 3), 0x0ull | (0x1ull << 4) | (0x5ull << 8));
    feed(0x3, 0x80808080);
    CHECK(gs::gp_read(gs::kRegPrim) == 0x3u);
    CHECK(gs::gp_read(gs::kRegRgbaq) == 0x80808080u);
    feed(0x0000123400005678ull, 0xDEADBEEFDEADBEEFull);  // XYZ2, then padding
    CHECK(gs::gp_read(gs::kRegXyz2) == 0x0000123400005678ull);
    CHECK_FALSE(gif::in_primitive());
    // The next qword is a new tag: NREG 2 (A+D, UV), NLOOP 2 = 4 doublewords = 2 qwords.
    feed(giftag(2, 0, 0, 0, 1, 2), 0xEull | (0x3ull << 4));
    feed(0xAAAA, 0x1111);  // A+D outputs nothing; UV = 0x1111
    CHECK(gs::gp_read(gs::kRegUv) == 0x1111u);
    feed(0xBBBB, 0x2222);
    CHECK(gs::gp_read(gs::kRegUv) == 0x2222u);
    CHECK_FALSE(gif::in_primitive());
}

// -------------------------------------------------------------------------------- IMAGE
TEST_CASE("gif: IMAGE sends NLOOP qwords as HWREG writes; FLG 3 is IMAGE too") {
    Guest g;
    const u64 before = gs::hwreg_writes();
    feed(giftag(2, 1, 0, 0, 2, 0), 0);
    feed(1, 2);
    feed(3, 4);
    CHECK(gs::hwreg_writes() == before + 4);
    CHECK(gs::gp_read(gs::kRegHwreg) == 4u);
    CHECK_FALSE(gif::in_primitive());
    feed(giftag(1, 1, 0, 0, 3, 0), 0);
    feed(5, 6);
    CHECK(gs::hwreg_writes() == before + 6);
    CHECK_FALSE(gif::in_primitive());
}

TEST_CASE("gif: a primitive may be split across transfers; GIF_CTRL.RST drops it") {
    Guest g;
    Ctx* c = g.ctx;
    feed(giftag(3, 1, 0, 0, 0, 1), 0xE);
    feed(1, 0x4C);
    CHECK(gif::in_primitive());
    // GIF_TAG0..3 show the tag being processed.
    CHECK(mem_read32(c, 0x10003040u) == static_cast<u32>(giftag(3, 1, 0, 0, 0, 1)));
    CHECK(mem_read32(c, 0x10003050u) == static_cast<u32>(giftag(3, 1, 0, 0, 0, 1) >> 32));
    CHECK(mem_read32(c, 0x10003060u) == 0xEu);
    feed(2, 0x4C);  // "next transfer" continues the same primitive
    CHECK(gs::gp_read(0x4C) == 2u);
    CHECK(gif::in_primitive());
    mem_write32(c, 0x10003000u, 1);  // GIF_CTRL.RST
    CHECK_FALSE(gif::in_primitive());
    CHECK(mem_read32(c, 0x10003000u) == 0);  // RST reads 0
    feed(giftag(1, 1, 0, 0, 0, 1), 0xE);     // the next qword is a tag again
    feed(9, 0x4D);
    CHECK(gs::gp_read(0x4D) == 9u);
}

// --------------------------------------------------------------------------- GS events
TEST_CASE("gs: SIGNAL/LABEL update SIGLBLID under their masks; SIGNAL raises CSR.SIGNAL; unknown registers are dropped") {
    Guest g;
    Ctx* c = g.ctx;
    CHECK(gs::gp_write(gs::kRegSignal, 0xFFFF0000ull << 32 | 0x12345678u) == gs::kCsrSignal);
    CHECK(gs::siglblid() == 0x12340000u);
    CHECK(gs::gp_write(gs::kRegSignal, 0x0000FFFFull << 32 | 0xAAAABBBBu) == gs::kCsrSignal);
    CHECK(gs::siglblid() == 0x1234BBBBu);
    CHECK(gs::gp_write(gs::kRegLabel, 0xFFFFFFFFull << 32 | 0xCAFEF00Du) == 0);
    CHECK(mem_read64(c, kSiglblid) == (0xCAFEF00Dull << 32 | 0x1234BBBBu));
    CHECK(gs::gp_write(0x0B, 5) == 0);  // no such register
    CHECK(gs::gp_read(0x0B) == 0);
    CHECK(gs::gp_write(gs::kRegNop, 5) == 0);
}

TEST_CASE("gs: raise_events sets CSR bits; the GS interrupt (INTC 0) follows IMR; CSR write 1 clears") {
    Guest g;
    Ctx* c = g.ctx;
    mem_write64(c, kImr, 0xFF00);  // init_scr: everything masked
    gs::raise_events(gs::kCsrFinish);
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) != 0);
    CHECK((mem_read32(c, kIStat) & 1u) == 0);
    mem_write32(c, kCsr, gs::kCsrFinish);  // clear
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) == 0);
    mem_write64(c, kImr, 0xFF00 & ~(1u << 9));  // unmask FINISH
    gs::raise_events(gs::kCsrSignal);        // still masked
    CHECK((mem_read32(c, kIStat) & 1u) == 0);
    gs::raise_events(gs::kCsrFinish);
    CHECK((mem_read32(c, kIStat) & 1u) != 0);
    // CSR.RESET clears the event bits.
    mem_write32(c, kCsr, 1u << 9);
    CHECK((mem_read32(c, kCsr) & (gs::kCsrSignal | gs::kCsrFinish)) == 0);
}

// ----------------------------------------------------------------------- through the DMAC
TEST_CASE("gif: a GIF DMA's FINISH shows in CSR at the transfer's completion cycle, not before") {
    Guest g;
    Ctx* c = g.ctx;
    // draw_finish(): GIFtag (NLOOP 1, EOP, PACKED, A+D) + FINISH.
    mem_write64(c, kSrc, giftag(1, 1, 0, 0, 0, 1));
    mem_write64(c, kSrc + 8, 0xE);
    mem_write64(c, kSrc + 16, 1);
    mem_write64(c, kSrc + 24, 0x61);
    c->cycles = 3000;
    mem_write32(c, kD2 + 0x20, 2);            // QWC
    mem_write32(c, kD2 + 0x10, kSrc);         // MADR
    mem_write32(c, kD2 + 0x00, 0x101);        // CHCR: STR, DIR (libdma's normal send)
    const u64 done = 3000 + ps2::dmac::transfer_cycles(2);
    CHECK(done == 3000 + 16 + 4);
    c->cycles = done - 1;
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) == 0);
    CHECK((mem_read32(c, kD2) & 0x100u) != 0);
    c->cycles = done;
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) != 0);
    CHECK((mem_read32(c, kD2) & 0x100u) == 0);
    CHECK((mem_read32(c, 0x1000E010u) & (1u << 2)) != 0);  // CIS2
}

TEST_CASE("gif: a TTE DMAtag on channel 2 is skipped by the GIF") {
    Guest g;
    Ctx* c = g.ctx;
    // END tag with QWC 2 and TTE: the tag qword goes first and must not be parsed as a GIFtag.
    mem_write64(c, kSrc, 2ull | (7ull << 28));
    mem_write64(c, kSrc + 8, giftag(5, 0, 0, 0, 0, 1));  // would open a 5-loop primitive if parsed
    mem_write64(c, kSrc + 16, giftag(1, 1, 0, 0, 0, 1));
    mem_write64(c, kSrc + 24, 0xE);
    mem_write64(c, kSrc + 32, 0x77);
    mem_write64(c, kSrc + 40, 0x4C);
    mem_write32(c, kD2 + 0x30, kSrc);                    // TADR
    mem_write32(c, kD2 + 0x00, 0x100 | 0x4 | 0x40 | 1);  // STR, chain, TTE, DIR
    CHECK(gs::gp_read(0x4C) == 0x77u);
    CHECK_FALSE(gif::in_primitive());
    CHECK(gif::tags_seen() == 1);
}

// ------------------------------------------------------------------------------ FIFO / VIF1
TEST_CASE("gif: 128-bit stores to the GIF FIFO feed PATH3 and apply events at once") {
    Guest g;
    Ctx* c = g.ctx;
    mem_write64(c, 0x10006000u, giftag(1, 1, 0, 0, 0, 1));
    mem_write64(c, 0x10006008u, 0xE);
    mem_write64(c, 0x10006000u, 1);
    mem_write64(c, 0x10006008u, 0x61);
    CHECK((mem_read32(c, kCsr) & gs::kCsrFinish) != 0);
}

TEST_CASE("vif1: registers are storage; FBRST.RST clears them") {
    Guest g;
    Ctx* c = g.ctx;
    mem_write32(c, 0x10003C40u, 0x0104);  // VIF1_CYCLE
    mem_write32(c, 0x10003C70u, 0xAAAA);  // VIF1_MASK
    CHECK(mem_read32(c, 0x10003C40u) == 0x0104u);
    CHECK(mem_read32(c, 0x10003C70u) == 0xAAAAu);
    CHECK(mem_read32(c, 0x10003C00u) == 0);  // VIF1_STAT idle
    mem_write32(c, 0x10003C10u, 1);          // FBRST.RST
    CHECK(mem_read32(c, 0x10003C40u) == 0);
    CHECK(mem_read32(c, 0x10003C10u) == 0);
}

// ------------------------------------------------------------------------------ graph.elf
TEST_CASE("graph.elf: libgraph/libdraw over GIF DMA reach the last of the 20 sprites, then idle in SleepThread") {
    // ps2sdk's ee/graph/samples/graph.c: draw_setup_environment + FINISH, then per frame a GIF
    // DMA (normal mode) of one sprite + FINISH, draw_wait_finish (CSR.FINISH), graph_wait_vsync
    // (CSR.VSINT) and dma_wait_fast (BC0F on CPCOND0), 20 times; then graph_shutdown and
    // SleepThread. The last sprite (loop0 = 19) ends at ((19*20+100)+2048)<<4 = 0x9E00,
    // ((19*10+100)+2048)<<4 = 0x9220 (XYZ2 = X | Y << 16, Z 0).
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "samples" / "graph.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    Guest g;
    Ctx* c = g.ctx;
    for (const Segment& seg : r.image.segments) {
        const u32 phys = seg.vaddr & kPhysMask;
        REQUIRE(phys + seg.memsz <= kRamSize);
        if (seg.filesz) std::memcpy(c->ram + phys, seg.bytes.data(), seg.filesz);
    }
    c->pc = r.image.entry;
    c->gpr[29].d[0] = 0x02000000u - 16;  // main_stub's initial $sp
    ps2::events_set_frame_limit(40);      // 21 vsync waits, then idle until the 40th field
    ps2::interp_run(c, 400000000);
    CHECK(c->exited);
    CHECK(c->exit_code == 0);
    CHECK(c->cycles == ps2::clock::vblank_start_cycle(40));  // stopped from idle, exactly there
    CHECK(gs::gp_read(gs::kRegXyz2) == 0x92209E00ull);
    CHECK(gs::vertex_kicks() >= 40);   // 20 sprites x 2 vertices, plus draw_clear's strips
    CHECK(gif::eops_seen() >= 22);     // environment + clear + 20 sprite packets, each EOP
    CHECK_FALSE(gif::in_primitive());
}
