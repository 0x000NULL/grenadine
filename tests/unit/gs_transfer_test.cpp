// M3.4: GS transfers (ps2/gs/transfer.h) through the GS register file and the GIF. Host->local
// uploads of every PSM (HWREG and GIF IMAGE), read back pixel by pixel and through the
// local->host stream; the pixel stream packing (4-bit low nibble first, 24-bit three bytes,
// rows not padded); rectangles with odd sizes, offsets and the 2048 wrap; registers latched at
// TRXDIR; data after the end and data without a transfer dropped; local->local copies in the
// four TRXPOS orders with overlap; the parameters of ps2tek's "GS Transfers" section.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <initializer_list>
#include <vector>

#include "ps2/gif.h"
#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"
#include "ps2/gs/transfer.h"

using namespace recomp;
namespace gs = ps2::gs;
namespace gif = ps2::gif;

namespace {

struct Reset {
    Reset() {
        gs::reset();
        gif::reset();
    }
    ~Reset() {
        gs::reset();
        gif::reset();
    }
};

u64 bitbltbuf(u64 sbp, u64 sbw, u64 spsm, u64 dbp, u64 dbw, u64 dpsm) {
    return sbp | sbw << 16 | spsm << 24 | dbp << 32 | dbw << 48 | dpsm << 56;
}
u64 trxpos(u64 ssax, u64 ssay, u64 dsax, u64 dsay, u64 dir = 0) {
    return ssax | ssay << 16 | dsax << 32 | dsay << 48 | dir << 59;
}
u64 trxreg(u64 w, u64 h) { return w | h << 32; }

void setup(u64 blt, u64 pos, u64 reg) {
    (void)gs::gp_write(gs::kRegBitbltbuf, blt);
    (void)gs::gp_write(gs::kRegTrxpos, pos);
    (void)gs::gp_write(gs::kRegTrxreg, reg);
}

u32 mask_of(u32 bits) { return bits >= 32 ? 0xFFFFFFFFu : (1u << bits) - 1u; }

/// Packs pixel values into the little-endian stream of `bits` per pixel, padded to doublewords.
std::vector<u64> pack(const std::vector<u32>& px, u32 bits) {
    std::vector<u64> out;
    u64 acc = 0;
    u32 n = 0, pos = 0;
    std::vector<u8> bytes;
    for (const u32 v : px) {
        acc |= static_cast<u64>(v & mask_of(bits)) << n;
        n += bits;
        while (n >= 8) {
            bytes.push_back(static_cast<u8>(acc));
            acc >>= 8;
            n -= 8;
        }
    }
    if (n) bytes.push_back(static_cast<u8>(acc));
    while (bytes.size() % 8) bytes.push_back(0);
    for (pos = 0; pos < bytes.size(); pos += 8) {
        u64 d = 0;
        for (u32 b = 0; b < 8; ++b) d |= static_cast<u64>(bytes[pos + b]) << (8 * b);
        out.push_back(d);
    }
    return out;
}

u32 pattern(u32 i, u32 j, u32 bits) { return (i * 0x9E3779B1u + j * 0x85EBCA77u + 0x1234567u) & mask_of(bits); }

}  // namespace

TEST_CASE("gs transfer: host->local via HWREG for every PSM, read back per pixel and via local->host") {
    const u32 psms[] = {gs::PSMCT32, gs::PSMCT24, gs::PSMCT16, gs::PSMCT16S, gs::PSMT8,  gs::PSMT4, gs::PSMT8H,
                        gs::PSMT4HL, gs::PSMT4HH, gs::PSMZ32,  gs::PSMZ24,   gs::PSMZ16, gs::PSMZ16S};
    for (const u32 psm : psms) {
        CAPTURE(psm);
        Reset r;
        const u32 bits = gs::psm_transfer_bits(psm);
        const u32 w = 37, h = 11, dx = 5, dy = 3, bp = 100, bw = 2;  // odd sizes: partial doublewords
        std::vector<u32> px;
        for (u32 j = 0; j < h; ++j)
            for (u32 i = 0; i < w; ++i) px.push_back(pattern(i, j, bits));
        const std::vector<u64> stream = pack(px, bits);
        setup(bitbltbuf(0, 0, 0, bp, bw, psm), trxpos(0, 0, dx, dy), trxreg(w, h));
        (void)gs::gp_write(gs::kRegTrxdir, 0);
        for (std::size_t k = 0; k < stream.size(); ++k) {
            CHECK(gs::transfer::host_to_local_active());
            (void)gs::gp_write(gs::kRegHwreg, stream[k]);
        }
        CHECK(!gs::transfer::host_to_local_active());
        CHECK(gs::transfer::pixels_written() == static_cast<u64>(w) * h);
        u32 bad = 0;
        for (u32 j = 0; j < h; ++j)
            for (u32 i = 0; i < w; ++i) bad += gs::read_pixel(psm, bp, bw, dx + i, dy + j) != pattern(i, j, bits);
        CHECK(bad == 0);
        // Outside the rectangle nothing changed (for the upper-bit modes the rest of the cell stays 0 too).
        CHECK(gs::vram_read32(0) == 0);
        CHECK(gs::read_pixel(psm, bp, bw, dx - 1, dy) == 0);
        CHECK(gs::read_pixel(psm, bp, bw, dx + w, dy) == 0);
        CHECK(gs::read_pixel(psm, bp, bw, dx, dy + h) == 0);

        // Local->host of the same rectangle gives the uploaded stream back.
        setup(bitbltbuf(bp, bw, psm, 0, 0, 0), trxpos(dx, dy, 0, 0), trxreg(w, h));
        (void)gs::gp_write(gs::kRegTrxdir, 1);
        std::vector<u64> back;
        while (gs::transfer::readback_pending() && back.size() <= stream.size()) back.push_back(gs::transfer::read64());
        CHECK(back == stream);
        CHECK(gs::transfer::read64() == 0);
    }
}

TEST_CASE("gs transfer: stream packing - 4-bit low nibble first, 24-bit three bytes per pixel, rows unpadded") {
    Reset r;
    // PSMT4, 3x2: pixels 1..6 in one doubleword 0x654321.
    setup(bitbltbuf(0, 0, 0, 0, 2, gs::PSMT4), trxpos(0, 0, 0, 0), trxreg(3, 2));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    (void)gs::gp_write(gs::kRegHwreg, 0x654321u);
    CHECK(!gs::transfer::host_to_local_active());
    CHECK(gs::read_pixel(gs::PSMT4, 0, 2, 0, 0) == 1);
    CHECK(gs::read_pixel(gs::PSMT4, 0, 2, 1, 0) == 2);
    CHECK(gs::read_pixel(gs::PSMT4, 0, 2, 2, 0) == 3);
    CHECK(gs::read_pixel(gs::PSMT4, 0, 2, 0, 1) == 4);
    CHECK(gs::read_pixel(gs::PSMT4, 0, 2, 2, 1) == 6);

    // PSMCT24, 8x1 = 24 bytes = 3 doublewords; pixel 2 straddles the first two.
    gs::reset();
    setup(bitbltbuf(0, 0, 0, 0, 1, gs::PSMCT24), trxpos(0, 0, 0, 0), trxreg(8, 1));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    (void)gs::gp_write(gs::kRegHwreg, 0x2211CCBBAA998877ull);  // p0, p1, first 2 bytes of p2
    (void)gs::gp_write(gs::kRegHwreg, 0x00FFEEDD66554433ull);  // last byte of p2, p3, p4, 1 byte of p5
    CHECK(gs::transfer::host_to_local_active());
    (void)gs::gp_write(gs::kRegHwreg, 0);
    CHECK(!gs::transfer::host_to_local_active());
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 0, 0) == 0x998877u);
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 1, 0) == 0xCCBBAAu);
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 2, 0) == 0x332211u);  // straddles doublewords 0 and 1
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 3, 0) == 0x665544u);
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 4, 0) == 0xFFEEDDu);
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 7, 0) == 0);
    // CT24 upload leaves bits 24-31 of the destination words untouched.
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 1, 0, 0) == 0x00998877u);
}

TEST_CASE("gs transfer: GIF IMAGE mode with A+D register setup writes VRAM") {
    Reset r;
    // PACKED A+D: BITBLTBUF, TRXPOS, TRXREG, TRXDIR; then IMAGE with 2 qwords (4x2 PSMCT32 = 32 bytes).
    const u64 ad = 0xE;
    (void)gif::path3_qword(4 | 1ull << 60, ad);  // NLOOP 4, PACKED, NREG 1, A+D
    (void)gif::path3_qword(bitbltbuf(0, 0, 0, 64, 1, gs::PSMCT32), gs::kRegBitbltbuf);
    (void)gif::path3_qword(trxpos(0, 0, 10, 20), gs::kRegTrxpos);
    (void)gif::path3_qword(trxreg(4, 2), gs::kRegTrxreg);
    (void)gif::path3_qword(0, gs::kRegTrxdir);
    (void)gif::path3_qword(2 | 1ull << 15 | 2ull << 58, 0);  // NLOOP 2, EOP, IMAGE
    (void)gif::path3_qword(0x2222222211111111ull, 0x4444444433333333ull);
    (void)gif::path3_qword(0x6666666655555555ull, 0x8888888877777777ull);
    CHECK(!gs::transfer::host_to_local_active());
    CHECK(gs::read_pixel(gs::PSMCT32, 64, 1, 10, 20) == 0x11111111u);
    CHECK(gs::read_pixel(gs::PSMCT32, 64, 1, 13, 20) == 0x44444444u);
    CHECK(gs::read_pixel(gs::PSMCT32, 64, 1, 10, 21) == 0x55555555u);
    CHECK(gs::read_pixel(gs::PSMCT32, 64, 1, 13, 21) == 0x88888888u);
}

TEST_CASE("gs transfer: destination wraps at 2048, registers latched at TRXDIR, extra data dropped") {
    Reset r;
    setup(bitbltbuf(0, 0, 0, 0, 32, gs::PSMCT32), trxpos(0, 0, 2046, 2047), trxreg(4, 2));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    // Changing the registers now does not affect the running transfer.
    setup(bitbltbuf(0, 0, 0, 500, 1, gs::PSMT4), trxpos(0, 0, 0, 0), trxreg(1, 1));
    const u64 d[4] = {0x0000000200000001ull, 0x0000000400000003ull, 0x0000000600000005ull, 0x0000000800000007ull};
    for (const u64 v : d) (void)gs::gp_write(gs::kRegHwreg, v);
    CHECK(!gs::transfer::host_to_local_active());
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 32, 2046, 2047) == 1);
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 32, 2047, 2047) == 2);
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 32, 0, 2047) == 3);
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 32, 1, 2047) == 4);
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 32, 2046, 0) == 5);  // y wraps too
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 32, 1, 0) == 8);
    // Beyond the end: dropped, nothing else written.
    const u64 before = gs::transfer::pixels_written();
    (void)gs::gp_write(gs::kRegHwreg, ~0ull);
    CHECK(gs::transfer::pixels_written() == before);
    // A transfer that ends inside a doubleword ignores the rest of it: 3 pixels of 16 bits.
    setup(bitbltbuf(0, 0, 0, 0, 1, gs::PSMCT16), trxpos(0, 0, 0, 0), trxreg(3, 1));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    (void)gs::gp_write(gs::kRegHwreg, 0xDDDD'CCCC'BBBB'AAAAull);
    CHECK(!gs::transfer::host_to_local_active());
    CHECK(gs::read_pixel(gs::PSMCT16, 0, 1, 2, 0) == 0xCCCC);
    CHECK(gs::read_pixel(gs::PSMCT16, 0, 1, 3, 0) == 0);
    // RRW = 0: no transfer; TRXDIR 3: stops a running one.
    setup(bitbltbuf(0, 0, 0, 0, 1, gs::PSMCT32), trxpos(0, 0, 0, 0), trxreg(0, 5));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    CHECK(!gs::transfer::host_to_local_active());
    setup(bitbltbuf(0, 0, 0, 0, 1, gs::PSMCT32), trxpos(0, 0, 0, 0), trxreg(8, 8));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    CHECK(gs::transfer::host_to_local_active());
    (void)gs::gp_write(gs::kRegTrxdir, 3);
    CHECK(!gs::transfer::host_to_local_active());
}

TEST_CASE("gs transfer: local->local copies, the four TRXPOS orders, overlap, CT32 -> Z32") {
    Reset r;
    auto fill_row = [] {
        gs::vram_reset();
        for (u32 x = 0; x < 6; ++x) gs::write_pixel(gs::PSMCT32, 0, 1, x, 0, 0xA0 + x);  // a b c d e f
    };
    auto row = [](u32 y = 0) {
        std::vector<u32> v;
        for (u32 x = 0; x < 6; ++x) v.push_back(gs::read_pixel(gs::PSMCT32, 0, 1, x, y));
        return v;
    };
    // Copy x 0..4 -> x 1..5 in place. Left to right re-reads what it just wrote (smear);
    // right to left is a clean shift.
    for (const u32 order : {0u, 1u}) {
        fill_row();
        setup(bitbltbuf(0, 1, gs::PSMCT32, 0, 1, gs::PSMCT32), trxpos(0, 0, 1, 0, order), trxreg(5, 1));
        (void)gs::gp_write(gs::kRegTrxdir, 2);
        CHECK(row() == std::vector<u32>{0xA0, 0xA0, 0xA0, 0xA0, 0xA0, 0xA0});
    }
    for (const u32 order : {2u, 3u}) {
        fill_row();
        setup(bitbltbuf(0, 1, gs::PSMCT32, 0, 1, gs::PSMCT32), trxpos(0, 0, 1, 0, order), trxreg(5, 1));
        (void)gs::gp_write(gs::kRegTrxdir, 2);
        CHECK(row() == std::vector<u32>{0xA0, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4});
    }
    // Vertical overlap: rows 0..2 -> rows 1..3. Top-down (order 0/2) smears, bottom-up (1/3) shifts.
    for (const u32 order : {0u, 1u, 2u, 3u}) {
        CAPTURE(order);
        gs::vram_reset();
        for (u32 y = 0; y < 4; ++y) gs::write_pixel(gs::PSMCT32, 0, 1, 0, y, 0xB0 + y);
        setup(bitbltbuf(0, 1, gs::PSMCT32, 0, 1, gs::PSMCT32), trxpos(0, 0, 0, 1, order), trxreg(1, 3));
        (void)gs::gp_write(gs::kRegTrxdir, 2);
        const bool bottom_up = order == 1 || order == 3;
        CHECK(gs::read_pixel(gs::PSMCT32, 0, 1, 0, 3) == (bottom_up ? 0xB2u : 0xB0u));
        CHECK(gs::read_pixel(gs::PSMCT32, 0, 1, 0, 1) == 0xB0u);
        CHECK(!gs::transfer::host_to_local_active());
    }
    // Between buffers and formats of equal size: CT32 at bp 0 -> Z32 at bp 64 (other swizzle).
    gs::vram_reset();
    for (u32 y = 0; y < 9; ++y)
        for (u32 x = 0; x < 9; ++x) gs::write_pixel(gs::PSMCT32, 0, 1, x, y, x << 8 | y);
    setup(bitbltbuf(0, 1, gs::PSMCT32, 64, 1, gs::PSMZ32), trxpos(0, 0, 3, 4), trxreg(9, 9));
    (void)gs::gp_write(gs::kRegTrxdir, 2);
    u32 bad = 0;
    for (u32 y = 0; y < 9; ++y)
        for (u32 x = 0; x < 9; ++x) bad += gs::read_pixel(gs::PSMZ32, 64, 1, 3 + x, 4 + y) != (x << 8 | y);
    CHECK(bad == 0);
    // T4 -> T4 partial rectangle.
    gs::vram_reset();
    for (u32 y = 0; y < 5; ++y)
        for (u32 x = 0; x < 7; ++x) gs::write_pixel(gs::PSMT4, 0, 2, x, y, (x + y) & 0xF);
    setup(bitbltbuf(0, 2, gs::PSMT4, 200, 2, gs::PSMT4), trxpos(1, 1, 30, 17), trxreg(5, 3));
    (void)gs::gp_write(gs::kRegTrxdir, 2);
    bad = 0;
    for (u32 y = 0; y < 3; ++y)
        for (u32 x = 0; x < 5; ++x) bad += gs::read_pixel(gs::PSMT4, 200, 2, 30 + x, 17 + y) != ((x + 1 + y + 1) & 0xF);
    CHECK(bad == 0);
    CHECK(gs::read_pixel(gs::PSMT4, 200, 2, 35, 17) == 0);
}

TEST_CASE("gs transfer: HWREG without a transfer is dropped; transfer state is reset by gs::reset") {
    Reset r;
    (void)gs::gp_write(gs::kRegHwreg, 0x1234);
    CHECK(gs::transfer::pixels_written() == 0);
    CHECK(gs::hwreg_writes() == 1);
    setup(bitbltbuf(0, 0, 0, 0, 1, gs::PSMCT32), trxpos(0, 0, 0, 0), trxreg(2, 2));
    (void)gs::gp_write(gs::kRegTrxdir, 0);
    CHECK(gs::transfer::host_to_local_active());
    u32 st[gs::transfer::kStateWords];
    gs::transfer::serialize(st);
    CHECK(st[0] == 0);   // direction host->local
    CHECK(st[12] == 2);  // RRW
    gs::reset();
    CHECK(!gs::transfer::host_to_local_active());
    gs::transfer::serialize(st);
    CHECK(st[0] == 3);
}
