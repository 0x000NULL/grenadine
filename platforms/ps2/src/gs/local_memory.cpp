// GS local memory and pixel addressing (ps2/gs/local_memory.h).
#include "ps2/gs/local_memory.h"

#include <cstdio>
#include <cstring>

namespace ps2::gs {

namespace detail {

u8 g_vram[kVramBytes];

void log_unknown_psm(u32 psm) {
    static bool logged[64] = {};
    if (!logged[psm & 63u]) {
        logged[psm & 63u] = true;
        std::fprintf(stderr, "gs: unknown pixel storage mode 0x%02x (addressed as PSMCT32)\n", psm);
    }
}

}  // namespace detail

using detail::g_vram;
using detail::load32;
using detail::store32;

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

u32 vram_read32(u32 word) { return load32(word & (kVramWords - 1)); }
void vram_write32(u32 word, u32 value) { store32(word & (kVramWords - 1), value); }
const u8* vram_bytes() { return g_vram; }
void vram_reset() { std::memset(g_vram, 0, sizeof g_vram); }

}  // namespace ps2::gs
