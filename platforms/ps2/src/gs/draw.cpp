// Software rasterizer (ps2/gs/draw.h). M3.5a: vertex queue + primitive assembly,
// 12.4 fixed-point coordinates with the top-left fill rule, scissor, flat/gouraud colour, Z test,
// alpha test, alpha blending, dither, frame/Z buffer writes in every colour/Z format.
// M3.5b: PRIM.TME textures the fragment colour (ps2/gs/texture.h) before the alpha test; the
// vertex ST/Q/UV are latched at the kick and interpolated perspective-correct in screen space.
// Drawing is synchronous, so FINISH/SIGNAL ordering in gs.cpp is unchanged (timing is M3.5c).
// M3.5e (speed, same pixels): fragments go through the pipeline a span (row run) at a time, with
// the per-span decisions hoisted, row addressing, and a blend table; see plot_span().
//
// Pixel (px, py) is sampled at its centre, (16 px + 8, 16 py + 8) in 12.4 units; this is the
// convention of Play!'s GL renderer (the oracle), where a vertex at an integer coordinate is a
// pixel edge. Sprites cover the pixels whose centre lies in [x0, x1) x [y0, y1).
#include "ps2/gs/draw.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"
#include "ps2/gs/texture.h"

namespace ps2::gs {

namespace {

constexpr u32 kRegXyoffset1 = 0x18, kRegPrmodecont = 0x1A, kRegPrmode = 0x1B, kRegScissor1 = 0x40,
              kRegAlpha1 = 0x42, kRegDimx = 0x44, kRegDthe = 0x45, kRegColclamp = 0x46, kRegTest1 = 0x47,
              kRegPabe = 0x49, kRegFba1 = 0x4A, kRegFrame1 = 0x4C, kRegZbuf1 = 0x4E;

enum PrimType : u32 { kPoint, kLine, kLineStrip, kTriangle, kTriStrip, kTriFan, kSprite };

struct Vertex {
    int x = 0, y = 0;  // 12.4, still in primitive space (XYOFFSET not yet subtracted)
    u32 z = 0;
    u8 c[4] = {};      // R G B A at the kick
    float s = 0, t = 0, q = 1;  // ST and RGBAQ.Q at the kick
    int u = 0, v = 0;           // UV (12.4) at the kick
};

struct Queue {
    Vertex v[3];
    u32 n = 0;
};

u64 g_pixels = 0;  // fragments that reached plot() inside the scissor, cumulative

Queue& Q() {
    static Queue q;
    return q;
}

/// Everything the pixel pipeline needs, decoded from the registers of the primitive's context.
struct State {
    bool iip = false, abe = false;
    bool tme = false, fst = false;
    Texture tex;
    int ofx = 0, ofy = 0;                    // 12.4
    int sx0 = 0, sx1 = 0, sy0 = 0, sy1 = 0;  // inclusive pixels
    u32 fbp = 0, fbw = 0, fpsm = 0, fbmask = 0;
    u32 zbp = 0, zpsm = PSMZ32;
    bool zmsk = false;
    bool ate = false, date = false, datm = false, zte = false;
    u32 atst = 0, aref = 0, afail = 0, ztst = 0;
    u32 ba = 0, bb = 0, bc = 0, bd = 0, fix = 0;
    bool pabe = false, colclamp = false, dthe = false, fba = false;
    u64 dimx = 0;
    // Derived once per primitive, not per fragment:
    u32 fbits = 32, zmax = 0xFFFFFFFFu;
    u32 fmask = 0, fmask_rgb = 0;  // FBMSK in the frame buffer's layout; _rgb also keeps the alpha
    const detail::Format* ff = nullptr;  // null for an unknown PSM: pixel_address(psm) logs it
    const detail::Format* zf = nullptr;
};

/// Format of a known PSM, else null (see State::ff).
const detail::Format* known_format(u32 psm) { return psm_valid(psm) ? &detail::format(psm) : nullptr; }

struct Rgba {
    int r, g, b, a;
};

[[gnu::always_inline]] inline Rgba decode(u32 bits, u32 v) {
    switch (bits) {
    case 24:
        return {static_cast<int>(v & 0xFF), static_cast<int>((v >> 8) & 0xFF), static_cast<int>((v >> 16) & 0xFF), 0x80};
    case 16:
        return {static_cast<int>((v & 0x1F) << 3), static_cast<int>(((v >> 5) & 0x1F) << 3),
                static_cast<int>(((v >> 10) & 0x1F) << 3), (v & 0x8000u) ? 0x80 : 0};
    default:
        return {static_cast<int>(v & 0xFF), static_cast<int>((v >> 8) & 0xFF), static_cast<int>((v >> 16) & 0xFF),
                static_cast<int>(v >> 24)};
    }
}

/// The 32-bit FBMSK (RGBA8 positions) in the layout of the frame buffer's pixel.
u32 mask_for(u32 psm, u32 m) {
    switch (psm_transfer_bits(psm)) {
    case 24: return m & 0xFFFFFFu;
    case 16: return ((m >> 3) & 0x1Fu) | ((m >> 6) & 0x3E0u) | ((m >> 9) & 0x7C00u) | ((m >> 16) & 0x8000u);
    default: return m;
    }
}

State load_state() {
    State s;
    const u64 prim = gp_read(kRegPrim);
    const u64 attr = (gp_read(kRegPrmodecont) & 1u) ? prim : gp_read(kRegPrmode);
    s.iip = (attr >> 3) & 1u;
    s.abe = (attr >> 6) & 1u;
    s.tme = (attr >> 4) & 1u;
    s.fst = (attr >> 8) & 1u;
    const u32 c = static_cast<u32>(attr >> 9) & 1u;
    const u64 ofs = gp_read(kRegXyoffset1 + c);
    s.ofx = static_cast<int>(ofs & 0xFFFFu);
    s.ofy = static_cast<int>((ofs >> 32) & 0xFFFFu);
    const u64 sc = gp_read(kRegScissor1 + c);
    s.sx0 = static_cast<int>(sc & 0x7FFu);
    s.sx1 = static_cast<int>((sc >> 16) & 0x7FFu);
    s.sy0 = static_cast<int>((sc >> 32) & 0x7FFu);
    s.sy1 = static_cast<int>((sc >> 48) & 0x7FFu);
    const u64 fr = gp_read(kRegFrame1 + c);
    s.fbp = static_cast<u32>(fr & 0x1FFu) * 32u;
    s.fbw = static_cast<u32>(fr >> 16) & 0x3Fu;
    s.fpsm = static_cast<u32>(fr >> 24) & 0x3Fu;
    s.fbmask = static_cast<u32>(fr >> 32);
    const u64 zb = gp_read(kRegZbuf1 + c);
    s.zbp = static_cast<u32>(zb & 0x1FFu) * 32u;
    switch (static_cast<u32>(zb >> 24) & 0xFu) {
    case 1: s.zpsm = PSMZ24; break;
    case 2: s.zpsm = PSMZ16; break;
    case 0xA: s.zpsm = PSMZ16S; break;
    default: s.zpsm = PSMZ32; break;
    }
    s.zmsk = (zb >> 32) & 1u;
    const u64 t = gp_read(kRegTest1 + c);
    s.ate = t & 1u;
    s.atst = static_cast<u32>(t >> 1) & 7u;
    s.aref = static_cast<u32>(t >> 4) & 0xFFu;
    s.afail = static_cast<u32>(t >> 12) & 3u;
    s.date = (t >> 14) & 1u;
    s.datm = (t >> 15) & 1u;
    s.zte = (t >> 16) & 1u;
    s.ztst = static_cast<u32>(t >> 17) & 3u;
    const u64 al = gp_read(kRegAlpha1 + c);
    s.ba = static_cast<u32>(al) & 3u;
    s.bb = static_cast<u32>(al >> 2) & 3u;
    s.bc = static_cast<u32>(al >> 4) & 3u;
    s.bd = static_cast<u32>(al >> 6) & 3u;
    s.fix = static_cast<u32>(al >> 32) & 0xFFu;
    s.pabe = gp_read(kRegPabe) & 1u;
    s.colclamp = gp_read(kRegColclamp) & 1u;
    s.dthe = gp_read(kRegDthe) & 1u;
    s.fba = gp_read(kRegFba1 + c) & 1u;
    s.dimx = gp_read(kRegDimx);
    if (s.tme) s.tex = texture_load(c);
    s.fbits = psm_transfer_bits(s.fpsm);
    const u32 zbits = psm_transfer_bits(s.zpsm);
    s.zmax = zbits == 32 ? 0xFFFFFFFFu : (1u << zbits) - 1u;
    s.fmask = mask_for(s.fpsm, s.fbmask);
    s.fmask_rgb = mask_for(s.fpsm, s.fbmask | 0xFF000000u);
    s.ff = known_format(s.fpsm);
    s.zf = known_format(s.zpsm);
    return s;
}

bool alpha_test(const State& s, u32 a) {
    switch (s.atst) {
    case 0: return false;
    case 2: return a < s.aref;
    case 3: return a <= s.aref;
    case 4: return a == s.aref;
    case 5: return a >= s.aref;
    case 6: return a > s.aref;
    case 7: return a != s.aref;
    default: return true;
    }
}

/// DIMX entry (x mod 4, y mod 4): signed 3 bits.
int dither_at(u64 dimx, u32 x, u32 y) {
    const int v = static_cast<int>((dimx >> (16 * (y & 3u) + 4 * (x & 3u))) & 7u);
    return v >= 4 ? v - 8 : v;
}

int fold(bool colclamp, int v) { return colclamp ? std::clamp(v, 0, 255) : (v & 0xFF); }

/// What the pixel pipeline needs for one span, decided once per span (M3.5e). A local of
/// plot_span() (span_pixels() is inlined into it), so the VRAM stores cannot alias it.
struct Span {
    bool wfb, fread, faddr, ztest, zwrite, blend, date, datm, dither, colclamp;
    u32 zmax, a, fbits, fmask, ztst;
    int cs[4];
    // Blend inputs as masks (all ones or zero), so the per-fragment blend has no branches:
    // A = (Cs & a_s) | (Cd & a_d), likewise B and D; C = (As & c_s) | (Ad & c_d) | (FIX & c_f).
    int a_s, a_d, b_s, b_d, d_s, d_d, c_s, c_d, c_f, fix;
    u64 dimx;
    u32 fpsm, fbp, fbw, zpsm, zbp;
    const detail::Format* ff;  // null for an unknown PSM: pixel_address(psm) logs it
    const detail::Format* zf;
};

/// The blend result per channel for every Cd, when C does not depend on Cd's alpha (C = As or
/// FIX): Cs and C are constant over a span, so the blend is a table lookup. Kept across spans
/// with the same inputs (all rows of a sprite or a flat triangle).
struct BlendLut {
    bool valid = false;
    int key[11] = {};
    u8 c[3][256] = {};
};

BlendLut g_lut;

constexpr int kLutMinSpan = 64;  // shorter spans compute the blend directly

/// The table for span `p`, built (or reused) when it pays off; null when the blend reads Ad.
const BlendLut* blend_lut(const Span& p, int n) {
    if (!p.blend || p.c_d || n < kLutMinSpan) return nullptr;
    const int cc = (p.cs[3] & p.c_s) | (p.fix & p.c_f);
    const int key[11] = {p.cs[0], p.cs[1], p.cs[2], cc, p.a_s, p.a_d, p.b_s, p.b_d, p.d_s, p.d_d, p.colclamp};
    if (g_lut.valid && std::equal(key, key + 11, g_lut.key)) return &g_lut;
    for (int i = 0; i < 3; ++i)
        for (int cd = 0; cd < 256; ++cd) {
            const int va = (p.cs[i] & p.a_s) | (cd & p.a_d);
            const int vb = (p.cs[i] & p.b_s) | (cd & p.b_d);
            const int vd = (p.cs[i] & p.d_s) | (cd & p.d_d);
            g_lut.c[i][cd] = static_cast<u8>(fold(p.colclamp, (((va - vb) * cc) >> 7) + vd));
        }
    std::copy(key, key + 11, g_lut.key);
    g_lut.valid = true;
    return &g_lut;
}

/// The per-fragment part of plot_span(); `zat(x)` is the fragment's Z. kPlain: no DATE, no dither,
/// no FBMSK, the frame buffer written and both buffers in separable layouts (row_pixel()); the
/// compiler then drops those branches from the common loop.
template <bool kPlain, class ZAt>
[[gnu::always_inline]] inline void span_pixels(const Span& p, int x0, int x1, u32 uy, ZAt zat) {
    const BlendLut* lut = blend_lut(p, x1 - x0 + 1);
    const bool wfb = kPlain || p.wfb, date = !kPlain && p.date, dither = !kPlain && p.dither;
    const u32 fmask = kPlain ? 0u : p.fmask;
    const u32 frow = kPlain ? row_word(*p.ff, p.fbp, p.fbw, uy) : 0u;
    const u32 zrow = kPlain ? row_word(*p.zf, p.zbp, p.fbw, uy) : 0u;
    // Addresses only for a buffer that is touched: an unknown PSM logs at its first access.
    auto faddr = [&](u32 x) {
        if (kPlain) return row_pixel(*p.ff, frow, x);
        return p.ff ? pixel_address(*p.ff, p.fbp, p.fbw, x, uy) : pixel_address(p.fpsm, p.fbp, p.fbw, x, uy);
    };
    auto zaddr = [&](u32 x) {
        if (kPlain) return row_pixel(*p.zf, zrow, x);
        return p.zf ? pixel_address(*p.zf, p.zbp, p.fbw, x, uy) : pixel_address(p.zpsm, p.zbp, p.fbw, x, uy);
    };
    for (int x = x0; x <= x1; ++x) {
        const u32 ux = static_cast<u32>(x);
        PixelAddr fa{};
        if (p.faddr) fa = faddr(ux);
        u32 old = 0;
        Rgba d{};
        if (p.fread) {
            old = read_pixel_at(fa);
            d = decode(p.fbits, old);
        }
        if (date) {
            const u32 bit = p.fbits == 32 ? (old >> 31) & 1u : p.fbits == 16 ? (old >> 15) & 1u : 0u;
            if (bit != static_cast<u32>(p.datm)) continue;
        }

        const u32 z = zat(x) & p.zmax;
        PixelAddr za{};
        if (p.ztest || p.zwrite) za = zaddr(ux);
        if (p.ztest) {
            const u32 zold = read_pixel_at(za);
            if (p.ztst == 0 || (p.ztst == 2 && z < zold) || (p.ztst == 3 && z <= zold)) continue;
        }

        if (wfb) {
            int c[3] = {p.cs[0], p.cs[1], p.cs[2]};
            if (lut) {
                c[0] = lut->c[0][d.r], c[1] = lut->c[1][d.g], c[2] = lut->c[2][d.b];
            } else if (p.blend) {  // Cv = ((A - B) * C >> 7) + D
                const int cd[3] = {d.r, d.g, d.b};
                const int cc = (p.cs[3] & p.c_s) | (d.a & p.c_d) | (p.fix & p.c_f);
                for (int i = 0; i < 3; ++i) {
                    const int va = (p.cs[i] & p.a_s) | (cd[i] & p.a_d);
                    const int vb = (p.cs[i] & p.b_s) | (cd[i] & p.b_d);
                    const int vd = (p.cs[i] & p.d_s) | (cd[i] & p.d_d);
                    c[i] = fold(p.colclamp, (((va - vb) * cc) >> 7) + vd);
                }
            }
            if (dither) {
                const int dm = dither_at(p.dimx, ux, uy);
                for (int& v : c) v = fold(p.colclamp, v + dm);
            }
            u32 px;
            switch (p.fbits) {
            case 24: px = static_cast<u32>(c[0]) | static_cast<u32>(c[1]) << 8 | static_cast<u32>(c[2]) << 16; break;
            case 16:
                px = static_cast<u32>(c[0] >> 3) | static_cast<u32>(c[1] >> 3) << 5 | static_cast<u32>(c[2] >> 3) << 10 |
                     ((p.a >> 7) & 1u) << 15;
                break;
            default:
                px = static_cast<u32>(c[0]) | static_cast<u32>(c[1]) << 8 | static_cast<u32>(c[2]) << 16 | p.a << 24;
                break;
            }
            if (fmask) px = (old & fmask) | (px & ~fmask);
            write_pixel_at(fa, px);
        }
        if (p.zwrite) write_pixel_at(za, z);
    }
}

/// Fragments (x0..x1, y), all of colour `col`, fragment x at depth `zat(x)`, through scissor,
/// tests, blend, dither and the buffer writes; one fragment is the span x..x.
template <class ZAt>
void plot_span(const State& s, int x0, int x1, int y, ZAt zat, const int col[4]) {
    if (y < s.sy0 || y > s.sy1) return;
    x0 = std::max(x0, s.sx0);
    x1 = std::min(x1, s.sx1);
    if (x0 > x1) return;
    g_pixels += static_cast<u64>(x1 - x0 + 1);  // M3.5c: GS fill cost, see draw_pixels()

    const bool apass = !s.ate || alpha_test(s, static_cast<u32>(col[3]));
    bool wfb = true, wz = true, walpha = true;
    if (!apass) {  // AFAIL: 0 KEEP, 1 FB_ONLY, 2 ZB_ONLY, 3 RGB_ONLY
        wfb = s.afail == 1 || s.afail == 3;
        wz = s.afail == 2;
        walpha = s.afail == 1;
        if (!wfb && !wz) return;
    }

    Span p{};
    p.wfb = wfb;
    p.blend = s.abe && !(s.pabe && !(col[3] & 0x80));
    p.fmask = walpha ? s.fmask : s.fmask_rgb;
    p.fbits = s.fbits;
    p.date = s.date;
    p.datm = s.datm;
    p.fread = s.date || (wfb && (p.blend || p.fmask));
    p.faddr = s.date || wfb;
    p.ztest = s.zte && s.ztst != 1;
    p.ztst = s.ztst;
    p.zwrite = wz && !s.zmsk;
    p.zmax = s.zmax;
    p.dither = s.dthe && s.fbits == 16;
    p.dimx = s.dimx;
    p.colclamp = s.colclamp;
    auto m = [](bool b) { return b ? -1 : 0; };  // A, B, D: 0 Cs, 1 Cd, 2 zero; C: 0 As, 1 Ad, 2 FIX
    p.a_s = m(s.ba == 0), p.a_d = m(s.ba == 1), p.b_s = m(s.bb == 0), p.b_d = m(s.bb == 1);
    p.d_s = m(s.bd == 0), p.d_d = m(s.bd == 1), p.c_s = m(s.bc == 0), p.c_d = m(s.bc == 1), p.c_f = m(s.bc >= 2);
    p.fix = static_cast<int>(s.fix);
    for (int i = 0; i < 4; ++i) p.cs[i] = col[i];
    p.a = static_cast<u32>(col[3]) | (s.fba ? 0x80u : 0u);
    p.fpsm = s.fpsm, p.fbp = s.fbp, p.fbw = s.fbw, p.zpsm = s.zpsm, p.zbp = s.zbp;
    p.ff = s.ff, p.zf = s.zf;

    const u32 uy = static_cast<u32>(y);
    if (!p.date && !p.dither && !p.fmask && p.wfb && p.ff && p.ff->separable && p.zf && p.zf->separable)
        span_pixels<true>(p, x0, x1, uy, zat);
    else
        span_pixels<false>(p, x0, x1, uy, zat);
}

void plot(const State& s, int x, int y, u32 z, const int col[4]) {
    plot_span(s, x, x, y, [z](int) { return z; }, col);
}

/// Texel coordinates of one vertex.
void vertex_uv(const State& s, const Vertex& v, double& u, double& w) {
    if (s.fst) {
        u = v.u / 16.0;
        w = v.v / 16.0;
    } else {
        const double q = v.q != 0.0f ? v.q : 1.0;
        u = v.s / q * s.tex.width();
        w = v.t / q * s.tex.height();
    }
}

/// Texel coordinates at screen-space weights l[0..n) of vertices p[0..n); FST=0 interpolates
/// S, T and Q linearly and divides (perspective correct), FST=1 interpolates U, V.
void pixel_uv(const State& s, const Vertex* const p[], const double l[], int n, double& u, double& w) {
    double a = 0, b = 0, q = 0;
    for (int i = 0; i < n; ++i) {
        if (s.fst) {
            a += p[i]->u * l[i];
            b += p[i]->v * l[i];
        } else {
            a += p[i]->s * l[i];
            b += p[i]->t * l[i];
            q += p[i]->q * l[i];
        }
    }
    if (s.fst) {
        u = a / 16.0;
        w = b / 16.0;
    } else {
        if (q == 0.0) q = 1.0;
        u = a / q * s.tex.width();
        w = b / q * s.tex.height();
    }
}

/// Textures `c` (RGBA doubles) at (u, v) when PRIM.TME is set.
void texture_px(const State& s, double u, double v, bool mag, double c[4]) {
    if (!s.tme) return;
    int ci[4] = {static_cast<int>(std::lround(c[0])), static_cast<int>(std::lround(c[1])),
                 static_cast<int>(std::lround(c[2])), static_cast<int>(std::lround(c[3]))};
    texture_shade(s.tex, u, v, mag, ci);
    for (int i = 0; i < 4; ++i) c[i] = ci[i];
}

/// Magnification (texels per pixel <= 1) from the texel-space gradients: u, v per vertex over
/// pixel positions x, y (a plane through three vertices).
bool magnified(const double x[3], const double y[3], const double u[3], const double v[3]) {
    const double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (det == 0.0) return true;
    auto g = [&](const double f[3], double& dx, double& dy) {
        dx = ((f[1] - f[0]) * (y[2] - y[0]) - (f[2] - f[0]) * (y[1] - y[0])) / det;
        dy = ((x[1] - x[0]) * (f[2] - f[0]) - (x[2] - x[0]) * (f[1] - f[0])) / det;
    };
    double udx, udy, vdx, vdy;
    g(u, udx, udy);
    g(v, vdx, vdy);
    return std::max(std::hypot(udx, vdx), std::hypot(udy, vdy)) <= 1.0;
}

void put(const State& s, int x, int y, u32 z, const double c[4]) {
    const int ci[4] = {static_cast<int>(std::lround(c[0])), static_cast<int>(std::lround(c[1])),
                       static_cast<int>(std::lround(c[2])), static_cast<int>(std::lround(c[3]))};
    plot(s, x, y, z, ci);
}

u32 clamp_z(double z) { return z <= 0.0 ? 0u : z >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<u32>(z); }

constexpr int ceil16(int v) { return (v + 15) >> 4; }

void draw_point(const State& s, const Vertex& v) {
    double c[4] = {double(v.c[0]), double(v.c[1]), double(v.c[2]), double(v.c[3])};
    if (s.tme) {
        double u, w;
        vertex_uv(s, v, u, w);
        texture_px(s, u, w, true, c);
    }
    put(s, (v.x - s.ofx) >> 4, (v.y - s.ofy) >> 4, v.z, c);
}

/// Major-axis DDA: one pixel per column (row for steep lines) whose centre the line passes.
/// `last` is the flat-shading vertex.
void draw_line(const State& s, Vertex a, Vertex b, const Vertex& last) {
    double ax = (a.x - s.ofx) / 16.0, ay = (a.y - s.ofy) / 16.0;
    double bx = (b.x - s.ofx) / 16.0, by = (b.y - s.ofy) / 16.0;
    const bool xmaj = std::fabs(bx - ax) >= std::fabs(by - ay);
    if (xmaj ? ax > bx : ay > by) {
        std::swap(a, b);
        std::swap(ax, bx);
        std::swap(ay, by);
    }
    const double m0 = xmaj ? ax : ay, m1 = xmaj ? bx : by, n0 = xmaj ? ay : ax;
    const double d = m1 - m0;
    double flat[4];
    for (int i = 0; i < 4; ++i) flat[i] = last.c[i];
    if (d == 0.0) {  // a zero-length line is its one pixel
        if (s.tme) {
            double u, w;
            vertex_uv(s, last, u, w);
            texture_px(s, u, w, true, flat);
        }
        put(s, static_cast<int>(std::floor(ax)), static_cast<int>(std::floor(ay)), last.z, flat);
        return;
    }
    const double slope = (xmaj ? by - ay : bx - ax) / d;
    double ua = 0, wa = 0, ub = 0, wb = 0;
    bool mag = true;
    if (s.tme) {
        vertex_uv(s, a, ua, wa);
        vertex_uv(s, b, ub, wb);
        mag = std::hypot(ub - ua, wb - wa) <= std::hypot(bx - ax, by - ay);
    }
    const Vertex* const pv[2] = {&a, &b};
    const int lo = std::max(static_cast<int>(std::ceil(m0 - 0.5)), xmaj ? s.sx0 : s.sy0);
    const int hi = std::min(static_cast<int>(std::ceil(m1 - 0.5)), (xmaj ? s.sx1 : s.sy1) + 1);
    for (int m = lo; m < hi; ++m) {
        const double along = m + 0.5 - m0;
        const int n = static_cast<int>(std::floor(n0 + along * slope));
        const double t = along / d;
        double c[4];
        for (int i = 0; i < 4; ++i) c[i] = s.iip ? a.c[i] + (b.c[i] - a.c[i]) * t : flat[i];
        if (s.tme) {
            const double l[2] = {1.0 - t, t};
            double u, w;
            pixel_uv(s, pv, l, 2, u, w);
            texture_px(s, u, w, mag, c);
        }
        put(s, xmaj ? m : n, xmaj ? n : m, clamp_z(a.z + (static_cast<double>(b.z) - a.z) * t), c);
    }
}

void draw_triangle(const State& s, Vertex v0, Vertex v1, Vertex v2) {
    const Vertex last = v2;
    const Vertex* p[3] = {&v0, &v1, &v2};
    long long xs[3], ys[3];
    for (int i = 0; i < 3; ++i) {
        xs[i] = p[i]->x - s.ofx;
        ys[i] = p[i]->y - s.ofy;
    }
    auto edge = [&](int a, int b, long long px, long long py) {
        return (xs[b] - xs[a]) * (py - ys[a]) - (ys[b] - ys[a]) * (px - xs[a]);
    };
    long long area = edge(0, 1, xs[2], ys[2]);
    if (area == 0) return;
    if (area < 0) {  // one orientation only: the edge tests below want the interior positive
        std::swap(p[1], p[2]);
        std::swap(xs[1], xs[2]);
        std::swap(ys[1], ys[2]);
        area = -area;
    }
    // With the interior positive, an edge a->b is a top edge when dy == 0 && dx > 0 and a left
    // edge when dy < 0; pixels exactly on those belong to the triangle, on the others they do not.
    bool tl[3];  // edge i is the one opposite vertex i: (i+1) -> (i+2)
    for (int i = 0; i < 3; ++i) {
        const int a = (i + 1) % 3, b = (i + 2) % 3;
        const long long dx = xs[b] - xs[a], dy = ys[b] - ys[a];
        tl[i] = dy < 0 || (dy == 0 && dx > 0);
    }
    const int minx = static_cast<int>(std::min({xs[0], xs[1], xs[2]})), maxx = static_cast<int>(std::max({xs[0], xs[1], xs[2]}));
    const int miny = static_cast<int>(std::min({ys[0], ys[1], ys[2]})), maxy = static_cast<int>(std::max({ys[0], ys[1], ys[2]}));
    const int x0 = std::max(ceil16(minx - 8), s.sx0), x1 = std::min((maxx - 8) >> 4, s.sx1);
    const int y0 = std::max(ceil16(miny - 8), s.sy0), y1 = std::min((maxy - 8) >> 4, s.sy1);
    bool mag = true;
    if (s.tme) {
        double X[3], Y[3], U[3], V[3];
        for (int i = 0; i < 3; ++i) {
            X[i] = xs[i] / 16.0;
            Y[i] = ys[i] / 16.0;
            vertex_uv(s, *p[i], U[i], V[i]);
        }
        mag = magnified(X, Y, U, V);
    }
    // The edge functions step exactly (integers) along a row: w_i(x + 1) = w_i(x) + step_i.
    long long step[3];
    for (int i = 0; i < 3; ++i) step[i] = -(ys[(i + 2) % 3] - ys[(i + 1) % 3]) * 16;
    auto zof = [&](const double l[3]) { return clamp_z(p[0]->z * l[0] + p[1]->z * l[1] + p[2]->z * l[2]); };
    // Flat and untextured: one colour, so each run of covered pixels in a row is one span.
    const bool flat = !s.iip && !s.tme;
    const int fcol[4] = {last.c[0], last.c[1], last.c[2], last.c[3]};
    for (int y = y0; y <= y1; ++y) {
        const long long py = y * 16 + 8;
        long long w[3];
        for (int i = 0; i < 3; ++i) w[i] = edge((i + 1) % 3, (i + 2) % 3, x0 * 16 + 8, py);
        int run = 0;  // covered pixels so far in the current run (flat)
        long long wrun[3] = {};
        for (int x = x0; x <= x1 + 1; ++x) {
            bool in = x <= x1;
            for (int i = 0; i < 3 && in; ++i) in = w[i] > 0 || (w[i] == 0 && tl[i]);
            if (flat) {
                if (in && run++ == 0) std::copy(w, w + 3, wrun);
                if (!in && run) {
                    const int xa = x - run;
                    auto zat = [&](int px) {
                        const long long d = px - xa;
                        const double l[3] = {double(wrun[0] + d * step[0]) / area, double(wrun[1] + d * step[1]) / area,
                                             double(wrun[2] + d * step[2]) / area};
                        return zof(l);
                    };
                    plot_span(s, xa, x - 1, y, zat, fcol);
                    run = 0;
                }
            } else if (in) {
                const double l[3] = {double(w[0]) / area, double(w[1]) / area, double(w[2]) / area};
                double c[4];
                for (int i = 0; i < 4; ++i)
                    c[i] = s.iip ? p[0]->c[i] * l[0] + p[1]->c[i] * l[1] + p[2]->c[i] * l[2] : last.c[i];
                if (s.tme) {
                    double tu, tv;
                    pixel_uv(s, p, l, 3, tu, tv);
                    texture_px(s, tu, tv, mag, c);
                }
                put(s, x, y, zof(l), c);
            }
            for (int i = 0; i < 3; ++i) w[i] += step[i];
        }
    }
}

void draw_sprite(const State& s, const Vertex& a, const Vertex& b) {
    const int xa = std::min(a.x, b.x) - s.ofx, xb = std::max(a.x, b.x) - s.ofx;
    const int ya = std::min(a.y, b.y) - s.ofy, yb = std::max(a.y, b.y) - s.ofy;
    const int x0 = std::max(ceil16(xa - 8), s.sx0), x1 = std::min(ceil16(xb - 8) - 1, s.sx1);
    const int y0 = std::max(ceil16(ya - 8), s.sy0), y1 = std::min(ceil16(yb - 8) - 1, s.sy1);
    const int col[4] = {b.c[0], b.c[1], b.c[2], b.c[3]};
    // Texel coordinates run linearly from vertex a to vertex b over their screen positions.
    double ua = 0, wa = 0, ub = 0, wb = 0, dx = 0, dy = 0;
    const int ax = a.x - s.ofx, ay = a.y - s.ofy, bx = b.x - s.ofx, by = b.y - s.ofy;
    bool mag = true;
    if (s.tme) {
        vertex_uv(s, a, ua, wa);
        vertex_uv(s, b, ub, wb);
        dx = bx != ax ? 16.0 / (bx - ax) : 0.0;
        dy = by != ay ? 16.0 / (by - ay) : 0.0;
        mag = std::fabs((ub - ua) * dx) <= 1.0 && std::fabs((wb - wa) * dy) <= 1.0;
    }
    for (int y = y0; y <= y1; ++y) {
        if (!s.tme) {
            plot_span(s, x0, x1, y, [&](int) { return b.z; }, col);
            continue;
        }
        for (int x = x0; x <= x1; ++x) {
            double c[4] = {double(col[0]), double(col[1]), double(col[2]), double(col[3])};
            const double fx = (x * 16 + 8 - ax) / 16.0 * dx, fy = (y * 16 + 8 - ay) / 16.0 * dy;
            texture_px(s, ua + (ub - ua) * fx, wa + (wb - wa) * fy, mag, c);
            put(s, x, y, b.z, c);
        }
    }
}

}  // namespace

void draw_kick(u32 reg, u64 value) {
    Queue& q = Q();
    if (reg == kRegPrim) {  // a PRIM write restarts primitive assembly
        q.n = 0;
        return;
    }
    const u32 type = static_cast<u32>(gp_read(kRegPrim) & 7u);
    if (type > kSprite) return;
    const u32 need = type == kPoint ? 1 : (type == kLine || type == kLineStrip || type == kSprite) ? 2 : 3;

    Vertex v;
    v.x = static_cast<int>(value & 0xFFFFu);
    v.y = static_cast<int>((value >> 16) & 0xFFFFu);
    v.z = (reg == kRegXyzf2 || reg == kRegXyzf3) ? static_cast<u32>(value >> 32) & 0xFFFFFFu : static_cast<u32>(value >> 32);
    const u64 rgbaq = gp_read(kRegRgbaq);
    for (int i = 0; i < 4; ++i) v.c[i] = static_cast<u8>(rgbaq >> (8 * i));
    const u64 st = gp_read(kRegSt), uv = gp_read(kRegUv);
    const u32 sb = static_cast<u32>(st), tb = static_cast<u32>(st >> 32), qb = static_cast<u32>(rgbaq >> 32);
    std::memcpy(&v.s, &sb, 4);
    std::memcpy(&v.t, &tb, 4);
    std::memcpy(&v.q, &qb, 4);
    v.u = static_cast<int>(uv & 0x3FFFu);
    v.v = static_cast<int>((uv >> 16) & 0x3FFFu);

    if (q.n == need) {  // full from an earlier non-drawing kick: the oldest vertex falls out
        for (u32 i = 1; i < need; ++i) q.v[i - 1] = q.v[i];
        --q.n;
    }
    q.v[q.n++] = v;
    if (reg == kRegXyz3 || reg == kRegXyzf3 || q.n < need) return;

    const State s = load_state();
    switch (type) {
    case kPoint: draw_point(s, q.v[0]); break;
    case kLine:
    case kLineStrip: draw_line(s, q.v[0], q.v[1], q.v[1]); break;
    case kSprite: draw_sprite(s, q.v[0], q.v[1]); break;
    default: draw_triangle(s, q.v[0], q.v[1], q.v[2]); break;
    }
    if (type == kLineStrip || type == kTriStrip) {
        for (u32 i = 1; i < need; ++i) q.v[i - 1] = q.v[i];
        q.n = need - 1;
    } else if (type == kTriFan) {
        q.v[1] = q.v[2];
        q.n = 2;
    } else {
        q.n = 0;
    }
}

void draw_reset() {
    Q() = Queue{};
    texture_reset();
    g_pixels = 0;
}

u64 draw_pixels() { return g_pixels; }

}  // namespace ps2::gs
