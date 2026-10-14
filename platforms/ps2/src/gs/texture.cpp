// Texture unit of the software rasterizer (ps2/gs/texture.h).
#include "ps2/gs/texture.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

namespace ps2::gs {

namespace {

constexpr u32 kRegClamp1 = 0x08, kRegTex1_1 = 0x14, kRegTexclut = 0x1C, kRegTexa = 0x3B;

/// The CLUT buffer: 512 halfwords. A CT32 entry i is (lo at [i], hi at [i + 256]), a CT16 entry i is [i].
struct Clut {
    std::array<u16, 512> e{};
    u32 cbp0 = 0, cbp1 = 0;
};

Clut& C() {
    static Clut c;
    return c;
}

bool indexed(u32 psm) { return psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; }
bool is4(u32 psm) { return psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH; }
bool is16(u32 psm) { return psm == PSMCT16 || psm == PSMCT16S; }

u32 field(u64 v, u32 lo, u32 bits) { return static_cast<u32>(v >> lo) & ((1u << bits) - 1u); }

struct Rgba {
    int r, g, b, a;
};

}  // namespace

Texture texture_load(u32 ctx) {
    Texture t;
    const u64 t0 = gp_read(kRegTex0_1 + ctx), t1 = gp_read(kRegTex1_1 + ctx), cl = gp_read(kRegClamp1 + ctx),
              ta = gp_read(kRegTexa);
    t.tbp = field(t0, 0, 14);
    t.tbw = field(t0, 14, 6);
    t.psm = field(t0, 20, 6);
    t.tw = std::min(field(t0, 26, 4), 10u);
    t.th = std::min(field(t0, 30, 4), 10u);
    t.tcc = field(t0, 34, 1);
    t.tfx = field(t0, 35, 2);
    t.cbp = field(t0, 37, 14);
    t.cpsm = field(t0, 51, 4);
    t.csa = field(t0, 56, 5);
    t.linear_mag = field(t1, 5, 1);       // MMAG: 0 nearest, 1 linear
    t.linear_min = field(t1, 6, 3) & 1u;  // MMIN: 1, 3, 5 are the linear ones; mip levels are ignored
    t.wms = field(cl, 0, 2);
    t.wmt = field(cl, 2, 2);
    t.minu = field(cl, 4, 10);
    t.maxu = field(cl, 14, 10);
    t.minv = field(cl, 24, 10);
    t.maxv = field(cl, 34, 10);
    t.ta0 = field(ta, 0, 8);
    t.aem = field(ta, 15, 1);
    t.ta1 = field(ta, 32, 8);
    return t;
}

void texture_reset() { C() = Clut{}; }

void texture_tex0_written(u64 tex0) {
    Clut& c = C();
    const u32 psm = field(tex0, 20, 6), cbp = field(tex0, 37, 14), cpsm = field(tex0, 51, 4), csa = field(tex0, 56, 5);
    const bool csm2 = field(tex0, 55, 1);
    switch (field(tex0, 61, 3)) {  // CLD (ps2tek "GS Textures")
    case 0: return;
    case 2: c.cbp0 = cbp; break;
    case 3: c.cbp1 = cbp; break;
    case 4:
        if (c.cbp0 == cbp) return;
        c.cbp0 = cbp;
        break;
    case 5:
        if (c.cbp1 == cbp) return;
        c.cbp1 = cbp;
        break;
    default: break;  // 1 (and the reserved 6, 7): load
    }
    if (!indexed(psm)) return;

    const bool bits4 = is4(psm), c16 = csm2 || is16(cpsm);
    const u32 n = bits4 ? 16u : 256u;
    const u32 base = bits4 ? (c16 ? csa * 16u : (csa & 15u) * 16u) : 0u;
    const u64 cl = gp_read(kRegTexclut);
    for (u32 i = 0; i < n; ++i) {
        u32 x, y, bw = 1, dst = i;
        if (csm2) {  // one line of CT16 at (COU * 16 + i, COV), CBW wide
            bw = field(cl, 0, 6);
            x = field(cl, 6, 6) * 16u + i;
            y = field(cl, 12, 10);
        } else {  // 8x2 (16 entries) or 16x16 (256 entries) pixels, CSM1 order
            const u32 w = bits4 ? 8u : 16u;
            x = i % w;
            y = i / w;
            if (!bits4) dst = (i & ~0x18u) | ((i & 8u) << 1) | ((i & 0x10u) >> 1);  // CSM1 8-bit: bits 3 and 4 swap
        }
        const u32 at = (base + dst) & (c16 ? 511u : 255u);
        if (c16) {
            c.e[at] = static_cast<u16>(read_pixel(cpsm == PSMCT16S ? PSMCT16S : PSMCT16, cbp, bw, x, y));
        } else {
            const u32 v = read_pixel(PSMCT32, cbp, bw, x, y);
            c.e[at] = static_cast<u16>(v);
            c.e[at + 256] = static_cast<u16>(v >> 16);
        }
    }
}

namespace {

Rgba from16(const Texture& t, u32 v) {
    Rgba r{static_cast<int>((v & 0x1F) << 3), static_cast<int>(((v >> 5) & 0x1F) << 3),
           static_cast<int>(((v >> 10) & 0x1F) << 3), static_cast<int>((v & 0x8000u) ? t.ta1 : t.ta0)};
    if (t.aem && !(v & 0x7FFFu)) r.a = 0;
    return r;
}

Rgba from32(u32 v) {
    return {static_cast<int>(v & 0xFF), static_cast<int>((v >> 8) & 0xFF), static_cast<int>((v >> 16) & 0xFF),
            static_cast<int>(v >> 24)};
}

/// The colour of texel (x, y), already wrapped into range.
Rgba texel(const Texture& t, u32 x, u32 y) {
    const u32 v = read_pixel(t.psm, t.tbp, t.tbw, x, y);
    if (indexed(t.psm)) {
        const Clut& c = C();
        const bool bits4 = is4(t.psm);
        if (is16(t.cpsm)) return from16(t, c.e[((bits4 ? t.csa * 16u : 0u) + v) & 511u]);
        const u32 i = ((bits4 ? (t.csa & 15u) * 16u : 0u) + v) & 255u;
        return from32(c.e[i] | static_cast<u32>(c.e[i + 256]) << 16);
    }
    switch (t.psm) {
    case PSMCT24: {
        Rgba r = from32(v & 0xFFFFFFu);
        r.a = (t.aem && !(v & 0xFFFFFFu)) ? 0 : static_cast<int>(t.ta0);
        return r;
    }
    case PSMCT16:
    case PSMCT16S: return from16(t, v);
    default: return from32(v);
    }
}

long wrap(u32 mode, u32 lo, u32 hi, u32 size, long i) {
    switch (mode) {
    case 0: return i & static_cast<long>(size - 1);                                    // REPEAT
    case 1: return std::clamp<long>(i, 0, static_cast<long>(size) - 1);                 // CLAMP
    case 2: return std::clamp<long>(i, static_cast<long>(lo), static_cast<long>(hi));   // REGION_CLAMP
    default: return (i & static_cast<long>(lo)) | static_cast<long>(hi);                // REGION_REPEAT
    }
}

Rgba fetch(const Texture& t, long i, long j) {
    return texel(t, static_cast<u32>(wrap(t.wms, t.minu, t.maxu, t.width(), i)),
                 static_cast<u32>(wrap(t.wmt, t.minv, t.maxv, t.height(), j)));
}

}  // namespace

void texture_shade(const Texture& t, double u, double v, bool mag, int col[4]) {
    if (!std::isfinite(u) || !std::isfinite(v)) u = v = 0.0;
    Rgba ct;
    if (mag ? t.linear_mag : t.linear_min) {
        const double bias = indexed(t.psm) ? 0.0 : 0.5;  // see texture.h
        const double fu = std::floor(u - bias), fv = std::floor(v - bias);
        const double wx = (u - bias) - fu, wy = (v - bias) - fv;
        const long i = static_cast<long>(fu), j = static_cast<long>(fv);
        const Rgba p[4] = {fetch(t, i, j), fetch(t, i + 1, j), fetch(t, i, j + 1), fetch(t, i + 1, j + 1)};
        auto mix = [&](int Rgba::*m) {
            const double top = p[0].*m + (p[1].*m - p[0].*m) * wx, bot = p[2].*m + (p[3].*m - p[2].*m) * wx;
            return static_cast<int>(std::lround(top + (bot - top) * wy));
        };
        ct = {mix(&Rgba::r), mix(&Rgba::g), mix(&Rgba::b), mix(&Rgba::a)};
    } else {
        ct = fetch(t, static_cast<long>(std::floor(u)), static_cast<long>(std::floor(v)));
    }

    const int cf[4] = {col[0], col[1], col[2], col[3]};
    const int tc[3] = {ct.r, ct.g, ct.b};
    switch (t.tfx) {
    case 0:  // MODULATE
        for (int k = 0; k < 3; ++k) col[k] = std::min((tc[k] * cf[k]) >> 7, 255);
        col[3] = t.tcc ? std::min((ct.a * cf[3]) >> 7, 255) : cf[3];
        break;
    case 1:  // DECAL
        for (int k = 0; k < 3; ++k) col[k] = tc[k];
        col[3] = t.tcc ? ct.a : cf[3];
        break;
    default:  // HIGHLIGHT (2), HIGHLIGHT2 (3)
        for (int k = 0; k < 3; ++k) col[k] = std::min(((tc[k] * cf[k]) >> 7) + cf[3], 255);
        col[3] = !t.tcc ? cf[3] : t.tfx == 2 ? std::min(ct.a + cf[3], 255) : ct.a;
        break;
    }
}

}  // namespace ps2::gs
