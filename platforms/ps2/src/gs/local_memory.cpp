// GS local memory and pixel addressing (ps2/gs/local_memory.h).
#include "ps2/gs/local_memory.h"

#include <cstdio>
#include <cstring>

namespace ps2::gs {

namespace {

u8 g_vram[kVramBytes];

enum class Layout { k32, k16, k8, k4 };

struct Format {
    Layout layout;
    const u8* blocks;  // [by][bx]
    u32 shift;         // upper-bits modes (T8H/T4HL/T4HH): field position inside the 32-bit cell
    u32 mask;          // field mask after the shift (32-bit layouts); unused for 16/8/4
};

void log_unknown(u32 psm) {
    static bool logged[64] = {};
    if (!logged[psm & 63u]) {
        logged[psm & 63u] = true;
        std::fprintf(stderr, "gs: unknown pixel storage mode 0x%02x (addressed as PSMCT32)\n", psm);
    }
}

Format format(u32 psm) {
    using namespace swizzle;
    switch (psm) {
    case PSMCT32: return {Layout::k32, kBlockCT32.data(), 0, 0xFFFFFFFFu};
    case PSMCT24: return {Layout::k32, kBlockCT32.data(), 0, 0x00FFFFFFu};
    case PSMT8H: return {Layout::k32, kBlockCT32.data(), 24, 0xFFu};
    case PSMT4HL: return {Layout::k32, kBlockCT32.data(), 24, 0xFu};
    case PSMT4HH: return {Layout::k32, kBlockCT32.data(), 28, 0xFu};
    case PSMZ32: return {Layout::k32, kBlockZ32.data(), 0, 0xFFFFFFFFu};
    case PSMZ24: return {Layout::k32, kBlockZ32.data(), 0, 0x00FFFFFFu};
    case PSMCT16: return {Layout::k16, kBlockCT16.data(), 0, 0xFFFFu};
    case PSMCT16S: return {Layout::k16, kBlockCT16S.data(), 0, 0xFFFFu};
    case PSMZ16: return {Layout::k16, kBlockZ16.data(), 0, 0xFFFFu};
    case PSMZ16S: return {Layout::k16, kBlockZ16S.data(), 0, 0xFFFFu};
    case PSMT8: return {Layout::k8, kBlockCT32.data(), 0, 0xFFu};
    case PSMT4: return {Layout::k4, kBlockCT16.data(), 0, 0xFu};
    default:
        log_unknown(psm);
        return {Layout::k32, kBlockCT32.data(), 0, 0xFFFFFFFFu};
    }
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

}  // namespace

bool psm_valid(u32 psm) {
    switch (psm) {
    case PSMCT32: case PSMCT24: case PSMCT16: case PSMCT16S: case PSMT8: case PSMT4: case PSMT8H:
    case PSMT4HL: case PSMT4HH: case PSMZ32: case PSMZ24: case PSMZ16: case PSMZ16S:
        return true;
    default:
        return false;
    }
}

u32 psm_transfer_bits(u32 psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

u32 psm_storage_bits(u32 psm) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: return 8;
    case PSMT4: return 4;
    default: return 32;
    }
}

u32 psm_page_width(u32 psm) { return psm_storage_bits(psm) >= 16 ? 64u : 128u; }
u32 psm_page_height(u32 psm) {
    switch (psm_storage_bits(psm)) {
    case 32: return 32;
    case 4: return 128;
    default: return 64;
    }
}

PixelAddr pixel_address(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    const Format f = format(psm);
    u32 page_w, page_h, block_w, block_h, blocks_per_row;
    switch (f.layout) {
    case Layout::k32: page_w = 64, page_h = 32, block_w = 8, block_h = 8, blocks_per_row = 8; break;
    case Layout::k16: page_w = 64, page_h = 64, block_w = 16, block_h = 8, blocks_per_row = 4; break;
    case Layout::k8: page_w = 128, page_h = 64, block_w = 16, block_h = 16, blocks_per_row = 8; break;
    default: page_w = 128, page_h = 128, block_w = 32, block_h = 16, blocks_per_row = 4; break;
    }
    const u32 pages_per_row = page_w == 64 ? bw : bw >> 1;
    const u32 page = (y / page_h) * pages_per_row + x / page_w;
    const u32 px = x % page_w, py = y % page_h;
    const u32 block = bp + 32u * page + f.blocks[(py / block_h) * blocks_per_row + px / block_w];
    const u32 bx = px % block_w, by = py % block_h;

    PixelAddr a{};
    switch (f.layout) {
    case Layout::k32:
        a.word = block * 64u + (by >> 1) * 16u + swizzle::column_word(bx, by);
        a.shift = f.shift;
        a.mask = f.mask;
        break;
    case Layout::k16:
        a.word = block * 64u + (by >> 1) * 16u + swizzle::column_word(bx & 7u, by);
        a.shift = 16u * (bx >> 3);
        a.mask = 0xFFFFu;
        break;
    case Layout::k8:
    case Layout::k4: {
        const u32 column = by >> 2, cy = by & 3u;
        const u32 swap = ((cy >> 1) ^ column) & 1u;
        const u32 x8 = (bx & 7u) ^ (swap << 2);
        const u32 sub = 2u * (bx >> 3) + ((cy >> 1) & 1u);  // byte (8-bit) or nibble (4-bit)
        a.word = block * 64u + column * 16u + swizzle::column_word(x8, cy);
        if (f.layout == Layout::k8) {
            a.shift = 8u * sub;
            a.mask = 0xFFu;
        } else {
            a.shift = 4u * sub;
            a.mask = 0xFu;
        }
        break;
    }
    }
    a.word &= kVramWords - 1;
    return a;
}

u32 read_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    const PixelAddr a = pixel_address(psm, bp, bw, x, y);
    return (load32(a.word) >> a.shift) & a.mask;
}

void write_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 value) {
    const PixelAddr a = pixel_address(psm, bp, bw, x, y);
    const u32 field = a.mask << a.shift;
    store32(a.word, (load32(a.word) & ~field) | ((value << a.shift) & field));
}

u32 vram_read32(u32 word) { return load32(word & (kVramWords - 1)); }
void vram_write32(u32 word, u32 value) { store32(word & (kVramWords - 1), value); }
const u8* vram_bytes() { return g_vram; }
void vram_reset() { std::memset(g_vram, 0, sizeof g_vram); }

}  // namespace ps2::gs
