// GS local memory (M3.4): 4 MB of VRAM and the pixel addressing of every pixel storage mode.
//
// Units (ps2tek "GS Transfers"/"GS Textures"/"GS Frame and Z Buffers": BITBLTBUF/TEX0 base
// pointers are "words/64", FRAME/ZBUF/DISPFB ones "words/2048", widths "pixels/64"):
//   word   = 4 bytes; VRAM = 1M words.
//   column = 16 words (64 bytes); block = 4 columns = 64 words (256 bytes);
//   page   = 32 blocks = 2048 words (8 KB); VRAM = 512 pages = 16384 blocks.
// A base pointer `bp` below is always in blocks (words/64); FRAME/ZBUF/DISPFB pointers are
// multiplied by 32 first. A buffer width `bw` is in units of 64 pixels.
//
// Geometry per storage mode (page = 8 KB whatever the PSM, so the pixel count per page follows
// from the bits per pixel; block and column are 1/32 and 1/128 of it):
//   32-bit  PSMCT32, PSMCT24, PSMZ32, PSMZ24, and the "upper bits" modes PSMT8H/T4HL/T4HH,
//           which live in bits 24-31 / 24-27 / 28-31 of a PSMCT32 pixel:
//           page 64x32, block 8x8 (8 x 4 blocks per page), column 8x2.
//   16-bit  PSMCT16, PSMCT16S, PSMZ16, PSMZ16S: page 64x64, block 16x8 (4 x 8), column 16x2.
//   8-bit   PSMT8: page 128x64, block 16x16 (8 x 4), column 16x4.
//   4-bit   PSMT4: page 128x128, block 32x16 (4 x 8), column 32x4.
// A buffer is a row-major grid of pages: page = (y / page_h) * pages_per_row + x / page_w, with
// pages_per_row = bw for 64-pixel-wide pages and bw / 2 for 128-pixel-wide ones (an odd bw is
// truncated for PSMT8/PSMT4, the same as Play!'s indexer). The final block number is
// bp + 32 * page + block_in_page, and the word address wraps at 4 MB.
//
// Where the arrangement comes from (docs: DECISIONS.md, the M3.4 entry): ps2tek, the allowed
// primary reference, names the formats, units and transfer registers but has no block/column
// tables. The tables below are therefore stated in closed form, as bit interleavings of the
// block/pixel coordinates, and were checked exhaustively (every pixel of a page, every PSM) in a
// throwaway harness against the arrangement Play! (BSD-2-Clause, read for behaviour only, never
// copied; LICENSES.md) implements; tests/unit/gs_memory_test.cpp pins the rows and spot values.
//   Block within a page, (bx, by) = block column/row, bit k of a value written v_k:
//     PSMCT32/T8   b = x0 | y0<<1 | x1<<2 | y1<<3 | x2<<4       rows: 0 1 4 5 16 17 20 21 / 2 3 6 7 ..
//     PSMCT16/T4   b = y0 | x0<<1 | y1<<2 | x1<<3 | y2<<4       rows: 0 2 8 10 / 1 3 9 11 / 4 6 12 14 ..
//     PSMCT16S     b = y0 | x0<<1 | y2<<2 | y1<<3 | x1<<4       rows: 0 2 16 18 / 1 3 17 19 / 8 10 24 26 ..
//     Z formats    the colour table of the same size XOR 24 (PSMZ32/Z24 from CT32, PSMZ16 from
//                  CT16, PSMZ16S from CT16S): Z buffers occupy the other half of each page row,
//                  which is what the "interleaved clear" of ps2tek's GS Special Effects relies on.
//                  Checked against Play! for Z32, Z16 and Z16S; Z24 shares Z32's arrangement.
//   Column (4 per block, stacked vertically: column = y_in_block / column_height).
//   Word within a 16-word column, (x, y) inside the column, x' = x mod 8:
//     w = x'0 | y0<<1 | (x'>>1)<<2   (32-bit: the 8x2 column is 0 1 4 5 8 9 12 13 / 2 3 6 7 ..)
//     16-bit: halfword = x >> 3 (x = 0..15), word as above.
//     8/4-bit (4 rows per column): rows 2-3 of even columns and rows 0-1 of odd columns use
//       x' ^ 4 in the word formula; byte (8-bit) / nibble (4-bit) = 2 * (x >> 3) + ((y >> 1) & 1).
#pragma once
#include <array>

#include "common/types.h"

namespace ps2::gs {

inline constexpr u32 kVramBytes = 4u << 20;
inline constexpr u32 kVramWords = kVramBytes / 4;
inline constexpr u32 kBlocks = kVramBytes / 256;  // 16384

/// Pixel storage modes (ps2tek "GS Transfers" BITBLTBUF format codes).
enum Psm : u32 {
    PSMCT32 = 0x00,
    PSMCT24 = 0x01,
    PSMCT16 = 0x02,
    PSMCT16S = 0x0A,
    PSMT8 = 0x13,
    PSMT4 = 0x14,
    PSMT8H = 0x1B,
    PSMT4HL = 0x24,
    PSMT4HH = 0x2C,
    PSMZ32 = 0x30,
    PSMZ24 = 0x31,
    PSMZ16 = 0x32,
    PSMZ16S = 0x3A,
};

/// True for the 13 codes above.
bool psm_valid(u32 psm);
/// Bits of one pixel in a transfer stream: 32, 24 (CT24/Z24), 16, 8 (T8, T8H), 4 (T4, T4HL/HH).
/// An unknown PSM counts as 32 (and is logged by its users).
u32 psm_transfer_bits(u32 psm);
/// Bits of the storage cell the address points at: 32 for every 32-bit-layout mode (including
/// CT24/Z24 and T8H/T4HL/T4HH), 16, 8 or 4.
u32 psm_storage_bits(u32 psm);
/// Page geometry in pixels.
u32 psm_page_width(u32 psm);
u32 psm_page_height(u32 psm);

/// Where one pixel lives: 32-bit word index (0..kVramWords-1) and the pixel's bit field in that
/// word (value = (word >> shift) & mask). CT24/Z24: shift 0, mask 0xFFFFFF; T8H: 24/0xFF;
/// T4HL: 24/0xF; T4HH: 28/0xF.
struct PixelAddr {
    u32 word;
    u32 shift;
    u32 mask;
};

/// Pixel (x, y) of the buffer at block `bp` with width `bw` (x64 pixels) in storage mode `psm`.
/// x and y are not limited to the buffer width; the page grid simply continues (and wraps at
/// 4 MB). An unknown PSM is addressed as PSMCT32. Defined inline below: it is the rasterizer's
/// per-fragment hot path.
inline PixelAddr pixel_address(u32 psm, u32 bp, u32 bw, u32 x, u32 y);

/// Reads a pixel right-aligned (CT24/Z24: 24 bits; T8H: 8; T4*: 4).
inline u32 read_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y);
/// Writes the pixel's field only; the other bits of the word are kept (CT24/Z24 keep bits
/// 24-31, T8H keeps 0-23, and so on).
inline void write_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 value);
/// The same at an address from pixel_address(), so a read-modify-write computes it once.
inline u32 read_pixel_at(const PixelAddr& a);
inline void write_pixel_at(const PixelAddr& a, u32 value);

/// VRAM words (little-endian storage; `vram_bytes()` is the guest byte order the hash uses).
u32 vram_read32(u32 word);
void vram_write32(u32 word, u32 value);
const u8* vram_bytes();
/// Zeroes VRAM (gs::reset()).
void vram_reset();

/// Block arrangement tables (block number inside a page), [by][bx]. Exposed for the tests.
namespace swizzle {
/// 8 x 4 blocks: PSMCT32 / PSMT8.
constexpr std::array<u8, 32> make_block32() {
    std::array<u8, 32> t{};
    for (u32 by = 0; by < 4; ++by)
        for (u32 bx = 0; bx < 8; ++bx)
            t[by * 8 + bx] = static_cast<u8>((bx & 1) | (by & 1) << 1 | ((bx >> 1) & 1) << 2 | ((by >> 1) & 1) << 3 |
                                             ((bx >> 2) & 1) << 4);
    return t;
}
/// 4 x 8 blocks: PSMCT16 / PSMT4.
constexpr std::array<u8, 32> make_block16() {
    std::array<u8, 32> t{};
    for (u32 by = 0; by < 8; ++by)
        for (u32 bx = 0; bx < 4; ++bx)
            t[by * 4 + bx] = static_cast<u8>((by & 1) | (bx & 1) << 1 | ((by >> 1) & 1) << 2 | ((bx >> 1) & 1) << 3 |
                                             ((by >> 2) & 1) << 4);
    return t;
}
/// 4 x 8 blocks: PSMCT16S.
constexpr std::array<u8, 32> make_block16s() {
    std::array<u8, 32> t{};
    for (u32 by = 0; by < 8; ++by)
        for (u32 bx = 0; bx < 4; ++bx)
            t[by * 4 + bx] = static_cast<u8>((by & 1) | (bx & 1) << 1 | ((by >> 2) & 1) << 2 | ((by >> 1) & 1) << 3 |
                                             ((bx >> 1) & 1) << 4);
    return t;
}
constexpr std::array<u8, 32> xor24(std::array<u8, 32> t) {
    for (u8& v : t) v = static_cast<u8>(v ^ 24u);
    return t;
}
inline constexpr std::array<u8, 32> kBlockCT32 = make_block32();
inline constexpr std::array<u8, 32> kBlockZ32 = xor24(kBlockCT32);
inline constexpr std::array<u8, 32> kBlockCT16 = make_block16();
inline constexpr std::array<u8, 32> kBlockCT16S = make_block16s();
inline constexpr std::array<u8, 32> kBlockZ16 = xor24(kBlockCT16);
inline constexpr std::array<u8, 32> kBlockZ16S = xor24(kBlockCT16S);

// First rows as they are usually printed, so a slip in the formulas cannot compile.
static_assert(kBlockCT32[0] == 0 && kBlockCT32[1] == 1 && kBlockCT32[2] == 4 && kBlockCT32[3] == 5 &&
              kBlockCT32[4] == 16 && kBlockCT32[5] == 17 && kBlockCT32[6] == 20 && kBlockCT32[7] == 21);
static_assert(kBlockCT32[8] == 2 && kBlockCT32[16] == 8 && kBlockCT32[24] == 10 && kBlockCT32[31] == 31);
static_assert(kBlockZ32[0] == 24 && kBlockZ32[4] == 8 && kBlockZ32[16] == 16 && kBlockZ32[20] == 0);
static_assert(kBlockCT16[0] == 0 && kBlockCT16[1] == 2 && kBlockCT16[2] == 8 && kBlockCT16[3] == 10 &&
              kBlockCT16[4] == 1 && kBlockCT16[8] == 4 && kBlockCT16[16] == 16 && kBlockCT16[31] == 31);
static_assert(kBlockCT16S[2] == 16 && kBlockCT16S[8] == 8 && kBlockCT16S[16] == 4 && kBlockCT16S[24] == 12 &&
              kBlockCT16S[31] == 31);
static_assert(kBlockZ16[0] == 24 && kBlockZ16[2] == 16 && kBlockZ16[16] == 8 && kBlockZ16[18] == 0);
static_assert(kBlockZ16S[0] == 24 && kBlockZ16S[2] == 8 && kBlockZ16S[8] == 16 && kBlockZ16S[10] == 0);

/// Word inside a 16-word column for (x mod 8, y mod 2).
constexpr u32 column_word(u32 x8, u32 y2) { return (x8 & 1u) | (y2 & 1u) << 1 | ((x8 >> 1) & 3u) << 2; }
static_assert(column_word(0, 0) == 0 && column_word(1, 0) == 1 && column_word(2, 0) == 4 && column_word(7, 0) == 13 &&
              column_word(0, 1) == 2 && column_word(7, 1) == 15);
}  // namespace swizzle

namespace detail {
extern u8 g_vram[kVramBytes];
void log_unknown_psm(u32 psm);

enum class Layout : u8 { k32, k16, k8, k4 };

/// Addressing of one PSM with the page/block geometry as log2, so an address is shifts and masks.
struct Format {
    bool known;
    Layout layout;
    u8 page_w, page_h, block_w, block_h, blocks_per_row;  // log2
    const u8* blocks;  // [by][bx]
    u32 shift;         // upper-bits modes (T8H/T4HL/T4HH): field position inside the 32-bit cell
    u32 mask;          // field mask after the shift
    // 32- and 16-bit layouts only (row_pixel()): word of in-page pixel (px, py) minus that of (0, py).
    bool separable = false;
    std::array<u32, 64> dx{};
};

/// Word offset of pixel (px, py) inside its page, 32- and 16-bit layouts (as in pixel_address()).
constexpr u32 page_word(const Format& f, u32 px, u32 py) {
    const u32 bx = px & ((1u << f.block_w) - 1u), by = py & ((1u << f.block_h) - 1u);
    return f.blocks[((py >> f.block_h) << f.blocks_per_row) + (px >> f.block_w)] * 64u + (by >> 1) * 16u +
           swizzle::column_word(bx & 7u, by);
}

constexpr Format make_format(u32 psm) {
    using namespace swizzle;
    constexpr Format k32{true, Layout::k32, 6, 5, 3, 3, 3, nullptr, 0, 0};
    constexpr Format k16{true, Layout::k16, 6, 6, 4, 3, 2, nullptr, 0, 0xFFFFu};
    auto with = [](Format f, const u8* blocks, u32 shift, u32 mask) {
        f.blocks = blocks;
        f.shift = shift;
        f.mask = mask;
        return f;
    };
    switch (psm) {
    case PSMCT32: return with(k32, kBlockCT32.data(), 0, 0xFFFFFFFFu);
    case PSMCT24: return with(k32, kBlockCT32.data(), 0, 0x00FFFFFFu);
    case PSMT8H: return with(k32, kBlockCT32.data(), 24, 0xFFu);
    case PSMT4HL: return with(k32, kBlockCT32.data(), 24, 0xFu);
    case PSMT4HH: return with(k32, kBlockCT32.data(), 28, 0xFu);
    case PSMZ32: return with(k32, kBlockZ32.data(), 0, 0xFFFFFFFFu);
    case PSMZ24: return with(k32, kBlockZ32.data(), 0, 0x00FFFFFFu);
    case PSMCT16: return with(k16, kBlockCT16.data(), 0, 0xFFFFu);
    case PSMCT16S: return with(k16, kBlockCT16S.data(), 0, 0xFFFFu);
    case PSMZ16: return with(k16, kBlockZ16.data(), 0, 0xFFFFu);
    case PSMZ16S: return with(k16, kBlockZ16S.data(), 0, 0xFFFFu);
    case PSMT8: return Format{true, Layout::k8, 7, 6, 4, 4, 3, kBlockCT32.data(), 0, 0xFFu};
    case PSMT4: return Format{true, Layout::k4, 7, 7, 5, 4, 2, kBlockCT16.data(), 0, 0xFu};
    default: return Format{false, Layout::k32, 6, 5, 3, 3, 3, kBlockCT32.data(), 0, 0xFFFFFFFFu};
    }
}

constexpr std::array<Format, 64> make_formats() {
    std::array<Format, 64> t{};
    for (u32 i = 0; i < 64; ++i) {
        t[i] = make_format(i);
        if (t[i].known && (t[i].layout == Layout::k32 || t[i].layout == Layout::k16)) {
            t[i].separable = true;
            for (u32 px = 0; px < 64; ++px) t[i].dx[px] = page_word(t[i], px, 0) - page_word(t[i], 0, 0);
        }
    }
    return t;
}
inline constexpr std::array<Format, 64> kFormats = make_formats();

/// The 32- and 16-bit block/column arrangements are separable: a word offset is a part that
/// depends on y plus one that depends on x, which is what lets row_pixel() step along a row.
constexpr bool rows_separable() {
    for (const Format& f : kFormats) {
        if (!f.separable) continue;
        for (u32 py = 0; py < (1u << f.page_h); ++py)
            for (u32 px = 0; px < 64; ++px)
                if (page_word(f, px, py) != page_word(f, 0, py) + f.dx[px]) return false;
    }
    return true;
}
static_assert(rows_separable());

/// An unknown PSM is logged once and addressed as PSMCT32.
inline const Format& format(u32 psm) {
    if (psm > 63 || !kFormats[psm].known) {
        log_unknown_psm(psm);
        return kFormats[PSMCT32];
    }
    return kFormats[psm];
}

inline u32 load32(u32 word) {
    const u8* p = g_vram + 4u * word;
    return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 |
           static_cast<u32>(p[3]) << 24;
}
inline void store32(u32 word, u32 v) {
    u8* p = g_vram + 4u * word;
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
    p[2] = static_cast<u8>(v >> 16);
    p[3] = static_cast<u8>(v >> 24);
}
}  // namespace detail

/// pixel_address() with the PSM already looked up (the rasterizer does it once per primitive).
inline PixelAddr pixel_address(const detail::Format& f, u32 bp, u32 bw, u32 x, u32 y) {
    const u32 pages_per_row = f.page_w == 6 ? bw : bw >> 1;
    const u32 page = (y >> f.page_h) * pages_per_row + (x >> f.page_w);
    const u32 px = x & ((1u << f.page_w) - 1u), py = y & ((1u << f.page_h) - 1u);
    const u32 block = bp + 32u * page + f.blocks[((py >> f.block_h) << f.blocks_per_row) + (px >> f.block_w)];
    const u32 bx = px & ((1u << f.block_w) - 1u), by = py & ((1u << f.block_h) - 1u);

    PixelAddr a{};
    switch (f.layout) {
    case detail::Layout::k32:
        a.word = block * 64u + (by >> 1) * 16u + swizzle::column_word(bx, by);
        a.shift = f.shift;
        a.mask = f.mask;
        break;
    case detail::Layout::k16:
        a.word = block * 64u + (by >> 1) * 16u + swizzle::column_word(bx & 7u, by);
        a.shift = 16u * (bx >> 3);
        a.mask = 0xFFFFu;
        break;
    case detail::Layout::k8:
    case detail::Layout::k4: {
        const u32 column = by >> 2, cy = by & 3u;
        const u32 swap = ((cy >> 1) ^ column) & 1u;
        const u32 x8 = (bx & 7u) ^ (swap << 2);
        const u32 sub = 2u * (bx >> 3) + ((cy >> 1) & 1u);  // byte (8-bit) or nibble (4-bit)
        a.word = block * 64u + column * 16u + swizzle::column_word(x8, cy);
        a.shift = (f.layout == detail::Layout::k8 ? 8u : 4u) * sub;
        a.mask = f.mask;
        break;
    }
    }
    a.word &= kVramWords - 1;
    return a;
}

inline PixelAddr pixel_address(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    return pixel_address(detail::format(psm), bp, bw, x, y);
}

inline u32 read_pixel_at(const PixelAddr& a) { return (detail::load32(a.word) >> a.shift) & a.mask; }

inline void write_pixel_at(const PixelAddr& a, u32 value) {
    const u32 field = a.mask << a.shift;
    detail::store32(a.word, (detail::load32(a.word) & ~field) | ((value << a.shift) & field));
}

/// pixel_address() along row y of a separable (32- or 16-bit) layout: row_word() once per row,
/// then row_pixel() per pixel, with the same result as pixel_address(f, bp, bw, x, y).
inline u32 row_word(const detail::Format& f, u32 bp, u32 bw, u32 y) {
    const u32 py = y & ((1u << f.page_h) - 1u);
    return (bp + 32u * ((y >> f.page_h) * bw)) * 64u + detail::page_word(f, 0, py);
}
inline PixelAddr row_pixel(const detail::Format& f, u32 row, u32 x) {
    PixelAddr a;
    a.word = (row + ((x >> 6) << 11) + f.dx[x & 63u]) & (kVramWords - 1);
    a.shift = f.layout == detail::Layout::k16 ? 16u * ((x >> 3) & 1u) : f.shift;
    a.mask = f.mask;
    return a;
}

inline u32 read_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y) { return read_pixel_at(pixel_address(psm, bp, bw, x, y)); }

inline void write_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 value) {
    write_pixel_at(pixel_address(psm, bp, bw, x, y), value);
}

}  // namespace ps2::gs
