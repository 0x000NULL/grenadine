// M3.4: GS local memory addressing (ps2/gs/local_memory.h). Every PSM: page coverage (a page is
// exactly 8 KB, every pixel a distinct cell) and write/read round trips over several pages;
// known addresses from the block/column arrangement (block tables row by row, column word order,
// 16-bit halves, 8-bit bytes and 4-bit nibbles incl. the swapped rows of odd/even columns);
// 4-bit/8-bit packing inside one word; PSMCT24 vs PSMZ24 placement; the upper-bits modes sharing
// a PSMCT32 cell; page grid and buffer width; the 4 MB wrap. The expected values are the layout
// written out by hand (DECISIONS.md, M3.4 entry: closed forms, cross-checked against Play!'s
// arrangement in a throwaway harness), not read back from the code.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <set>
#include <utility>
#include <vector>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

using namespace recomp;
namespace gs = ps2::gs;

namespace {

constexpr u32 kAllPsm[] = {gs::PSMCT32, gs::PSMCT24, gs::PSMCT16, gs::PSMCT16S, gs::PSMT8,  gs::PSMT4, gs::PSMT8H,
                           gs::PSMT4HL, gs::PSMT4HH, gs::PSMZ32,  gs::PSMZ24,   gs::PSMZ16, gs::PSMZ16S};

struct Reset {
    Reset() { gs::reset(); }
    ~Reset() { gs::reset(); }
};

u32 field_mask(u32 psm) {
    switch (gs::psm_transfer_bits(psm)) {
    case 24: return 0xFFFFFFu;
    case 16: return 0xFFFFu;
    case 8: return 0xFFu;
    case 4: return 0xFu;
    default: return 0xFFFFFFFFu;
    }
}

/// Word and bit position of a pixel, as one number for set membership.
u64 cell(const gs::PixelAddr& a) { return static_cast<u64>(a.word) << 8 | a.shift; }

}  // namespace

TEST_CASE("gs memory: geometry per PSM") {
    for (const u32 psm : kAllPsm) {
        CAPTURE(psm);
        CHECK(gs::psm_valid(psm));
        const u32 w = gs::psm_page_width(psm), h = gs::psm_page_height(psm);
        // A page is 8 KB whatever the format (ps2tek units: base pointers in words/2048 for frames).
        CHECK(static_cast<u64>(w) * h * gs::psm_storage_bits(psm) == 8192u * 8u);
    }
    CHECK(!gs::psm_valid(0x03));
    CHECK(gs::psm_transfer_bits(gs::PSMCT24) == 24);
    CHECK(gs::psm_transfer_bits(gs::PSMZ24) == 24);
    CHECK(gs::psm_transfer_bits(gs::PSMT8H) == 8);
    CHECK(gs::psm_transfer_bits(gs::PSMT4HH) == 4);
    CHECK(gs::psm_storage_bits(gs::PSMT8H) == 32);
}

TEST_CASE("gs memory: one page of every PSM covers exactly its 8 KB, each pixel a distinct cell") {
    for (const u32 psm : kAllPsm) {
        CAPTURE(psm);
        const u32 w = gs::psm_page_width(psm), h = gs::psm_page_height(psm);
        std::set<u64> cells;
        std::set<u32> words;
        const u32 bp = 64;  // page 2
        for (u32 y = 0; y < h; ++y) {
            for (u32 x = 0; x < w; ++x) {
                const gs::PixelAddr a = gs::pixel_address(psm, bp, 1, x, y);
                cells.insert(cell(a));
                words.insert(a.word);
                CHECK(a.word >= bp * 64);
                CHECK(a.word < bp * 64 + 2048);
            }
        }
        CHECK(cells.size() == static_cast<std::size_t>(w) * h);
        // Upper-bit modes use one field of each 32-bit cell; every other mode fills the page.
        CHECK(words.size() == 2048u);
    }
}

TEST_CASE("gs memory: write/read round trip over several pages for every PSM, fields do not collide") {
    Reset r;
    for (const u32 psm : kAllPsm) {
        CAPTURE(psm);
        gs::vram_reset();
        const u32 bw = 4;  // 256 px (2 pages of 128 or 4 of 64 per row)
        const u32 w = 256, h = 2 * gs::psm_page_height(psm) + 3;
        auto value = [&](u32 x, u32 y) { return (x * 2654435761u ^ y * 40503u ^ 0x5A5A5A5Au) & field_mask(psm); };
        for (u32 y = 0; y < h; ++y)
            for (u32 x = 0; x < w; ++x) gs::write_pixel(psm, 32, bw, x, y, value(x, y));
        u32 bad = 0;
        for (u32 y = 0; y < h; ++y)
            for (u32 x = 0; x < w; ++x) bad += gs::read_pixel(psm, 32, bw, x, y) != value(x, y);
        CHECK(bad == 0);
        // Nothing below the buffer's first block was touched.
        u32 below = 0;
        for (u32 i = 0; i < 32 * 64; ++i) below |= gs::vram_read32(i);
        CHECK(below == 0);
    }
}

TEST_CASE("gs memory: block tables row by row") {
    namespace sw = gs::swizzle;
    const std::vector<u8> ct32 = {0, 1, 4, 5, 16, 17, 20, 21, 2, 3, 6, 7, 18, 19, 22, 23,
                                  8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31};
    const std::vector<u8> z32 = {24, 25, 28, 29, 8, 9, 12, 13, 26, 27, 30, 31, 10, 11, 14, 15,
                                 16, 17, 20, 21, 0, 1, 4, 5, 18, 19, 22, 23, 2, 3, 6, 7};
    const std::vector<u8> ct16 = {0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15,
                                  16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31};
    const std::vector<u8> ct16s = {0, 2, 16, 18, 1, 3, 17, 19, 8, 10, 24, 26, 9, 11, 25, 27,
                                   4, 6, 20, 22, 5, 7, 21, 23, 12, 14, 28, 30, 13, 15, 29, 31};
    const std::vector<u8> z16 = {24, 26, 16, 18, 25, 27, 17, 19, 28, 30, 20, 22, 29, 31, 21, 23,
                                 8, 10, 0, 2, 9, 11, 1, 3, 12, 14, 4, 6, 13, 15, 5, 7};
    const std::vector<u8> z16s = {24, 26, 8, 10, 25, 27, 9, 11, 16, 18, 0, 2, 17, 19, 1, 3,
                                  28, 30, 12, 14, 29, 31, 13, 15, 20, 22, 4, 6, 21, 23, 5, 7};
    CHECK(std::vector<u8>(sw::kBlockCT32.begin(), sw::kBlockCT32.end()) == ct32);
    CHECK(std::vector<u8>(sw::kBlockZ32.begin(), sw::kBlockZ32.end()) == z32);
    CHECK(std::vector<u8>(sw::kBlockCT16.begin(), sw::kBlockCT16.end()) == ct16);
    CHECK(std::vector<u8>(sw::kBlockCT16S.begin(), sw::kBlockCT16S.end()) == ct16s);
    CHECK(std::vector<u8>(sw::kBlockZ16.begin(), sw::kBlockZ16.end()) == z16);
    CHECK(std::vector<u8>(sw::kBlockZ16S.begin(), sw::kBlockZ16S.end()) == z16s);
}

TEST_CASE("gs memory: known addresses, 32-bit layouts") {
    auto at = [](u32 psm, u32 bp, u32 bw, u32 x, u32 y) { return gs::pixel_address(psm, bp, bw, x, y); };
    // Column word order 0 1 4 5 8 9 12 13 / 2 3 6 7 10 11 14 15.
    CHECK(at(gs::PSMCT32, 0, 10, 0, 0).word == 0);
    CHECK(at(gs::PSMCT32, 0, 10, 1, 0).word == 1);
    CHECK(at(gs::PSMCT32, 0, 10, 2, 0).word == 4);
    CHECK(at(gs::PSMCT32, 0, 10, 7, 0).word == 13);
    CHECK(at(gs::PSMCT32, 0, 10, 0, 1).word == 2);
    CHECK(at(gs::PSMCT32, 0, 10, 7, 1).word == 15);
    // Columns stack vertically, 2 rows each: row 2 starts column 1 (word 16), row 6 column 3.
    CHECK(at(gs::PSMCT32, 0, 10, 0, 2).word == 16);
    CHECK(at(gs::PSMCT32, 0, 10, 0, 6).word == 48);
    CHECK(at(gs::PSMCT32, 0, 10, 7, 7).word == 63);
    // Blocks: (8,0) block 1, (16,0) block 4, (0,8) block 2, (32,0) block 16, (56,24) block 31.
    CHECK(at(gs::PSMCT32, 0, 10, 8, 0).word == 64);
    CHECK(at(gs::PSMCT32, 0, 10, 16, 0).word == 4 * 64);
    CHECK(at(gs::PSMCT32, 0, 10, 0, 8).word == 2 * 64);
    CHECK(at(gs::PSMCT32, 0, 10, 32, 0).word == 16 * 64);
    CHECK(at(gs::PSMCT32, 0, 10, 56, 24).word == 31 * 64);
    // Pages: 64x32, row-major by buffer width (bw = 10 -> 10 pages per row).
    CHECK(at(gs::PSMCT32, 0, 10, 64, 0).word == 2048);
    CHECK(at(gs::PSMCT32, 0, 10, 0, 32).word == 10 * 2048);
    CHECK(at(gs::PSMCT32, 0, 10, 130, 33).word == 12 * 2048 + 6);  // page 12, (2,1) -> column word 6
    // Base pointer in blocks: bp = 5 shifts by 5 blocks (not page aligned).
    CHECK(at(gs::PSMCT32, 5, 10, 0, 0).word == 5 * 64);
    // PSMZ32: block table XOR 24 -> (0,0) is block 24.
    CHECK(at(gs::PSMZ32, 0, 10, 0, 0).word == 24 * 64);
    CHECK(at(gs::PSMZ32, 0, 10, 32, 16).word == 0);
    CHECK(at(gs::PSMZ24, 0, 10, 32, 16).word == 0);
    // Fields.
    CHECK(at(gs::PSMCT32, 0, 1, 3, 3).mask == 0xFFFFFFFFu);
    CHECK(at(gs::PSMCT24, 0, 1, 3, 3).mask == 0xFFFFFFu);
    CHECK(at(gs::PSMCT24, 0, 1, 3, 3).shift == 0);
    CHECK(at(gs::PSMT8H, 0, 1, 3, 3).shift == 24);
    CHECK(at(gs::PSMT8H, 0, 1, 3, 3).mask == 0xFFu);
    CHECK(at(gs::PSMT4HL, 0, 1, 3, 3).shift == 24);
    CHECK(at(gs::PSMT4HL, 0, 1, 3, 3).mask == 0xFu);
    CHECK(at(gs::PSMT4HH, 0, 1, 3, 3).shift == 28);
    CHECK(at(gs::PSMT8H, 0, 1, 3, 3).word == at(gs::PSMCT32, 0, 1, 3, 3).word);
}

TEST_CASE("gs memory: known addresses, 16-bit layouts") {
    auto at = [](u32 psm, u32 x, u32 y) { return gs::pixel_address(psm, 0, 10, x, y); };
    // Halfword order in a 16x2 column: 0 2 8 10 16 18 24 26 1 3 9 11 17 19 25 27 / 4 6 12 ...
    // i.e. x < 8 low halves of the 32-bit order, x >= 8 the high halves.
    CHECK(at(gs::PSMCT16, 0, 0).word == 0);
    CHECK(at(gs::PSMCT16, 0, 0).shift == 0);
    CHECK(at(gs::PSMCT16, 1, 0).word == 1);
    CHECK(at(gs::PSMCT16, 2, 0).word == 4);
    CHECK(at(gs::PSMCT16, 8, 0).word == 0);
    CHECK(at(gs::PSMCT16, 8, 0).shift == 16);
    CHECK(at(gs::PSMCT16, 15, 1).word == 15);
    CHECK(at(gs::PSMCT16, 15, 1).shift == 16);
    CHECK(at(gs::PSMCT16, 0, 2).word == 16);
    // Blocks of 16x8: (16,0) block 2, (0,8) block 1, (0,16) block 4, (32,0) block 8, (0,32) 16.
    CHECK(at(gs::PSMCT16, 16, 0).word == 2 * 64);
    CHECK(at(gs::PSMCT16, 0, 8).word == 64);
    CHECK(at(gs::PSMCT16, 0, 16).word == 4 * 64);
    CHECK(at(gs::PSMCT16, 32, 0).word == 8 * 64);
    CHECK(at(gs::PSMCT16, 0, 32).word == 16 * 64);
    // Page 64x64.
    CHECK(at(gs::PSMCT16, 64, 0).word == 2048);
    CHECK(at(gs::PSMCT16, 0, 64).word == 10 * 2048);
    // PSMCT16S: (32,0) block 16, (0,16) block 8, (0,32) block 4.
    CHECK(at(gs::PSMCT16S, 32, 0).word == 16 * 64);
    CHECK(at(gs::PSMCT16S, 0, 16).word == 8 * 64);
    CHECK(at(gs::PSMCT16S, 0, 32).word == 4 * 64);
    // Z16/Z16S: XOR 24.
    CHECK(at(gs::PSMZ16, 0, 0).word == 24 * 64);
    CHECK(at(gs::PSMZ16, 32, 32).word == 0);
    CHECK(at(gs::PSMZ16S, 0, 0).word == 24 * 64);
    CHECK(at(gs::PSMZ16S, 32, 16).word == 0);
}

TEST_CASE("gs memory: known addresses, 8-bit and 4-bit layouts") {
    auto at = [](u32 psm, u32 x, u32 y) { return gs::pixel_address(psm, 0, 10, x, y); };
    // PSMT8 column 0 (rows 0-3), bytes: row 0 = 0 4 16 20 32 36 48 52 2 6 18 22 34 38 50 54
    // (byte index = 4 * word + byte), row 1 = 8 12 24 28 ..., row 2 = 33 37 49 53 1 5 17 21 ...
    auto byte_index = [&](u32 x, u32 y) {
        const gs::PixelAddr a = at(gs::PSMT8, x, y);
        return 4 * (a.word % 64) + a.shift / 8;
    };
    const u32 row0[16] = {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54};
    const u32 row1[16] = {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62};
    const u32 row2[16] = {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23};
    const u32 row3[16] = {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31};
    // Column 1 (rows 4-7) swaps the other pair of rows: row 4 = 96 100 112 116 64 68 80 84 ...
    const u32 row4[16] = {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86};
    const u32 row6[16] = {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119};
    for (u32 x = 0; x < 16; ++x) {
        CAPTURE(x);
        CHECK(byte_index(x, 0) == row0[x]);
        CHECK(byte_index(x, 1) == row1[x]);
        CHECK(byte_index(x, 2) == row2[x]);
        CHECK(byte_index(x, 3) == row3[x]);
        CHECK(byte_index(x, 4) == row4[x]);
        CHECK(byte_index(x, 6) == row6[x]);
        CHECK(byte_index(x, 8) == row0[x] + 128);   // column 2 = column 0 + 128 bytes
        CHECK(byte_index(x, 12) == row4[x] + 128);  // column 3 = column 1 + 128 bytes
    }
    // T8 blocks 16x16 in the CT32 arrangement, page 128x64.
    CHECK(at(gs::PSMT8, 16, 0).word == 64);
    CHECK(at(gs::PSMT8, 0, 16).word == 2 * 64);
    CHECK(at(gs::PSMT8, 64, 0).word == 16 * 64);
    CHECK(at(gs::PSMT8, 128, 0).word == 2048);
    CHECK(at(gs::PSMT8, 0, 64).word == 5 * 2048);  // bw 10 -> 5 pages of 128 per row

    // PSMT4: nibble index = 8 * word + nibble; row 0 = 0 8 32 40 64 72 96 104 2 10 ... 6 14 ...
    auto nib = [&](u32 x, u32 y) {
        const gs::PixelAddr a = at(gs::PSMT4, x, y);
        return 8 * (a.word % 64) + a.shift / 4;
    };
    const u32 t4row0[32] = {0, 8,  32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106,
                            4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110};
    const u32 t4row2[32] = {65, 73, 97, 105, 1, 9,  33, 41, 67, 75, 99, 107, 3, 11, 35, 43,
                            69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47};
    for (u32 x = 0; x < 32; ++x) {
        CAPTURE(x);
        CHECK(nib(x, 0) == t4row0[x]);
        CHECK(nib(x, 2) == t4row2[x]);
    }
    // Column 1 rows 0-1 swapped: (0,4) is nibble 64 + 128 of the block.
    CHECK(nib(0, 4) == 128 + 64);
    CHECK(nib(0, 6) == 128 + 1);
    // T4 blocks 32x16 in the CT16 arrangement, page 128x128.
    CHECK(at(gs::PSMT4, 32, 0).word == 2 * 64);
    CHECK(at(gs::PSMT4, 0, 16).word == 64);
    CHECK(at(gs::PSMT4, 0, 64).word == 16 * 64);
    CHECK(at(gs::PSMT4, 128, 0).word == 2048);
}

TEST_CASE("gs memory: 4-bit and 8-bit packing inside one word") {
    Reset r;
    // Word 0 of a PSMT4 buffer holds nibbles of (0,0) (4,2) (8,0) (12,2) (16,0) (20,2) (24,0) (28,2).
    const u32 px[8][2] = {{0, 0}, {4, 2}, {8, 0}, {12, 2}, {16, 0}, {20, 2}, {24, 0}, {28, 2}};
    for (u32 n = 0; n < 8; ++n) gs::write_pixel(gs::PSMT4, 0, 2, px[n][0], px[n][1], n + 1);
    CHECK(gs::vram_read32(0) == 0x87654321u);
    // Word 0 of a PSMT8 buffer holds bytes of (0,0) (4,2) (8,0) (12,2).
    gs::vram_reset();
    gs::write_pixel(gs::PSMT8, 0, 2, 0, 0, 0x11);
    gs::write_pixel(gs::PSMT8, 0, 2, 4, 2, 0x22);
    gs::write_pixel(gs::PSMT8, 0, 2, 8, 0, 0x33);
    gs::write_pixel(gs::PSMT8, 0, 2, 12, 2, 0x44);
    CHECK(gs::vram_read32(0) == 0x44332211u);
    // Little-endian bytes in the guest byte view.
    CHECK(gs::vram_bytes()[0] == 0x11);
    CHECK(gs::vram_bytes()[3] == 0x44);
    // A 16-bit buffer: (0,0) low half, (8,0) high half.
    gs::vram_reset();
    gs::write_pixel(gs::PSMCT16, 0, 1, 0, 0, 0xBEEF);
    gs::write_pixel(gs::PSMCT16, 0, 1, 8, 0, 0xDEAD);
    CHECK(gs::vram_read32(0) == 0xDEADBEEFu);
}

TEST_CASE("gs memory: PSMCT24 vs PSMZ24 placement, upper-bit modes share a CT32 cell") {
    Reset r;
    gs::vram_write32(0, 0x11223344u);
    gs::write_pixel(gs::PSMCT24, 0, 1, 0, 0, 0xABCDEF);
    CHECK(gs::vram_read32(0) == 0x11ABCDEFu);  // bits 24-31 kept
    CHECK(gs::read_pixel(gs::PSMCT24, 0, 1, 0, 0) == 0xABCDEF);
    CHECK(gs::read_pixel(gs::PSMCT32, 0, 1, 0, 0) == 0x11ABCDEFu);
    // Z24 at the same coordinates lives in block 24, not in word 0.
    gs::write_pixel(gs::PSMZ24, 0, 1, 0, 0, 0x654321);
    CHECK(gs::vram_read32(0) == 0x11ABCDEFu);
    CHECK(gs::vram_read32(24 * 64) == 0x00654321u);
    // A Z24 pixel of the page's right half (x 32..63) is in the CT24 left-half blocks.
    CHECK(gs::pixel_address(gs::PSMZ24, 0, 1, 32, 16).word == gs::pixel_address(gs::PSMCT24, 0, 1, 0, 0).word);
    // T8H / T4HL / T4HH write only their bits of the CT32 cell.
    gs::write_pixel(gs::PSMT8H, 0, 1, 0, 0, 0xA5);
    CHECK(gs::vram_read32(0) == 0xA5ABCDEFu);
    gs::write_pixel(gs::PSMT4HL, 0, 1, 0, 0, 0xC);
    CHECK(gs::vram_read32(0) == 0xACABCDEFu);
    gs::write_pixel(gs::PSMT4HH, 0, 1, 0, 0, 0x3);
    CHECK(gs::vram_read32(0) == 0x3CABCDEFu);
    CHECK(gs::read_pixel(gs::PSMT4HL, 0, 1, 0, 0) == 0xC);
    CHECK(gs::read_pixel(gs::PSMT4HH, 0, 1, 0, 0) == 0x3);
    CHECK(gs::read_pixel(gs::PSMT8H, 0, 1, 0, 0) == 0x3C);
    // CT24 leaves the T8H byte alone.
    gs::write_pixel(gs::PSMCT24, 0, 1, 0, 0, 0);
    CHECK(gs::vram_read32(0) == 0x3C000000u);
}

TEST_CASE("gs memory: addresses wrap at 4 MB; unknown PSM falls back to PSMCT32") {
    Reset r;
    // bp = last block; (8,0) is the next block -> block 16384 == block 0.
    CHECK(gs::pixel_address(gs::PSMCT32, gs::kBlocks - 1, 1, 8, 0).word == 0);
    gs::write_pixel(gs::PSMCT32, gs::kBlocks - 1, 1, 8, 0, 0xCAFEBABEu);
    CHECK(gs::vram_read32(0) == 0xCAFEBABEu);
    const gs::PixelAddr u = gs::pixel_address(0x07, 0, 1, 9, 3);
    const gs::PixelAddr c = gs::pixel_address(gs::PSMCT32, 0, 1, 9, 3);
    CHECK(u.word == c.word);
    CHECK(u.mask == c.mask);
}

TEST_CASE("gs memory: gs::reset clears VRAM") {
    gs::vram_write32(1234, 5);
    gs::reset();
    CHECK(gs::vram_read32(1234) == 0);
}

TEST_CASE("gs memory: row addressing (rasterizer fast path) matches pixel_address") {
    const u32 psms[] = {gs::PSMCT32, gs::PSMCT24, gs::PSMT8H, gs::PSMT4HL, gs::PSMT4HH, gs::PSMZ32,
                        gs::PSMZ24,  gs::PSMCT16, gs::PSMCT16S, gs::PSMZ16, gs::PSMZ16S};
    int bad = 0, n = 0;
    for (u32 psm : psms) {
        const gs::detail::Format& f = gs::detail::format(psm);
        CHECK(f.separable);
        for (u32 bp : {0u, 37u, gs::kBlocks - 3}) {
            for (u32 bw : {1u, 3u, 10u}) {
                for (u32 y = 0; y < 140; y += 5) {
                    const u32 row = gs::row_word(f, bp, bw, y);
                    for (u32 x = 0; x < 300; ++x) {
                        const gs::PixelAddr a = gs::row_pixel(f, row, x), b = gs::pixel_address(psm, bp, bw, x, y);
                        bad += a.word != b.word || a.shift != b.shift || a.mask != b.mask;
                        ++n;
                    }
                }
            }
        }
    }
    CHECK(n > 0);
    CHECK(bad == 0);
    CHECK_FALSE(gs::detail::format(gs::PSMT8).separable);
    CHECK_FALSE(gs::detail::format(gs::PSMT4).separable);
}
