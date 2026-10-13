// Untextured software rasterizer (ps2/gs/draw.h). M3.5a: vertex queue + primitive assembly,
// 12.4 fixed-point coordinates with the top-left fill rule, scissor, flat/gouraud colour, Z test,
// alpha test, alpha blending, dither, frame/Z buffer writes in every colour/Z format.
// Texturing (PRIM.TME) is M3.5b: textured primitives draw with their vertex colour for now.
// Drawing is synchronous, so FINISH/SIGNAL ordering in gs.cpp is unchanged (timing is M3.5c).
//
// Pixel (px, py) is sampled at its centre, (16 px + 8, 16 py + 8) in 12.4 units; this is the
// convention of Play!'s GL renderer (the oracle), where a vertex at an integer coordinate is a
// pixel edge. Sprites cover the pixels whose centre lies in [x0, x1) x [y0, y1).
#include "ps2/gs/draw.h"

#include <algorithm>
#include <cmath>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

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
};

struct Queue {
    Vertex v[3];
    u32 n = 0;
};

Queue& Q() {
    static Queue q;
    return q;
}

/// Everything the pixel pipeline needs, decoded from the registers of the primitive's context.
struct State {
    bool iip = false, abe = false;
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
};

State load_state() {
    State s;
    const u64 prim = gp_read(kRegPrim);
    const u64 attr = (gp_read(kRegPrmodecont) & 1u) ? prim : gp_read(kRegPrmode);
    s.iip = (attr >> 3) & 1u;
    s.abe = (attr >> 6) & 1u;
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
    return s;
}

struct Rgba {
    int r, g, b, a;
};

Rgba decode(u32 psm, u32 v) {
    switch (psm_transfer_bits(psm)) {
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
int dither_at(const State& s, u32 x, u32 y) {
    const int v = static_cast<int>((s.dimx >> (16 * (y & 3u) + 4 * (x & 3u))) & 7u);
    return v >= 4 ? v - 8 : v;
}

int fold(const State& s, int v) { return s.colclamp ? std::clamp(v, 0, 255) : (v & 0xFF); }

/// One fragment through scissor, tests, blend, dither and the buffer writes.
void plot(const State& s, int x, int y, u32 z, const int col[4]) {
    if (x < s.sx0 || x > s.sx1 || y < s.sy0 || y > s.sy1) return;
    const u32 ux = static_cast<u32>(x), uy = static_cast<u32>(y);

    const bool apass = !s.ate || alpha_test(s, static_cast<u32>(col[3]));
    bool wfb = true, wz = true, walpha = true;
    if (!apass) {  // AFAIL: 0 KEEP, 1 FB_ONLY, 2 ZB_ONLY, 3 RGB_ONLY
        wfb = s.afail == 1 || s.afail == 3;
        wz = s.afail == 2;
        walpha = s.afail == 1;
        if (!wfb && !wz) return;
    }

    const bool blend = s.abe && !(s.pabe && !(col[3] & 0x80));
    const u32 fmask = mask_for(s.fpsm, s.fbmask | (walpha ? 0u : 0xFF000000u));
    const u32 fbits = psm_transfer_bits(s.fpsm);
    u32 old = 0;
    if (s.date || (wfb && (blend || fmask))) old = read_pixel(s.fpsm, s.fbp, s.fbw, ux, uy);
    const Rgba d = decode(s.fpsm, old);
    if (s.date) {
        const u32 bit = fbits == 32 ? (old >> 31) & 1u : fbits == 16 ? (old >> 15) & 1u : 0u;
        if (bit != static_cast<u32>(s.datm)) return;
    }

    const u32 zbits = psm_transfer_bits(s.zpsm);
    const u32 zmax = zbits == 32 ? 0xFFFFFFFFu : (1u << zbits) - 1u;
    z &= zmax;
    if (s.zte && s.ztst != 1) {
        const u32 zold = read_pixel(s.zpsm, s.zbp, s.fbw, ux, uy);
        if (s.ztst == 0 || (s.ztst == 2 && z < zold) || (s.ztst == 3 && z <= zold)) return;
    }

    if (wfb) {
        int c[3] = {col[0], col[1], col[2]};
        if (blend) {  // Cv = ((A - B) * C >> 7) + D; A, B, D: 0 Cs, 1 Cd, 2 zero; C: 0 As, 1 Ad, 2 FIX
            const int cd[3] = {d.r, d.g, d.b};
            const int cc = s.bc == 0 ? col[3] : s.bc == 1 ? d.a : static_cast<int>(s.fix);
            for (int i = 0; i < 3; ++i) {
                const int a = s.ba == 0 ? col[i] : s.ba == 1 ? cd[i] : 0;
                const int b = s.bb == 0 ? col[i] : s.bb == 1 ? cd[i] : 0;
                const int dd = s.bd == 0 ? col[i] : s.bd == 1 ? cd[i] : 0;
                c[i] = fold(s, (((a - b) * cc) >> 7) + dd);
            }
        }
        if (s.dthe && fbits == 16) {
            const int dm = dither_at(s, ux, uy);
            for (int& v : c) v = fold(s, v + dm);
        }
        const u32 a = static_cast<u32>(col[3]) | (s.fba ? 0x80u : 0u);
        u32 px;
        switch (fbits) {
        case 24: px = static_cast<u32>(c[0]) | static_cast<u32>(c[1]) << 8 | static_cast<u32>(c[2]) << 16; break;
        case 16:
            px = static_cast<u32>(c[0] >> 3) | static_cast<u32>(c[1] >> 3) << 5 | static_cast<u32>(c[2] >> 3) << 10 |
                 ((a >> 7) & 1u) << 15;
            break;
        default:
            px = static_cast<u32>(c[0]) | static_cast<u32>(c[1]) << 8 | static_cast<u32>(c[2]) << 16 | a << 24;
            break;
        }
        if (fmask) px = (old & fmask) | (px & ~fmask);
        write_pixel(s.fpsm, s.fbp, s.fbw, ux, uy, px);
    }
    if (wz && !s.zmsk) write_pixel(s.zpsm, s.zbp, s.fbw, ux, uy, z);
}

void put(const State& s, int x, int y, u32 z, const double c[4]) {
    const int ci[4] = {static_cast<int>(std::lround(c[0])), static_cast<int>(std::lround(c[1])),
                       static_cast<int>(std::lround(c[2])), static_cast<int>(std::lround(c[3]))};
    plot(s, x, y, z, ci);
}

u32 clamp_z(double z) { return z <= 0.0 ? 0u : z >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<u32>(z); }

constexpr int ceil16(int v) { return (v + 15) >> 4; }

void draw_point(const State& s, const Vertex& v) {
    const double c[4] = {double(v.c[0]), double(v.c[1]), double(v.c[2]), double(v.c[3])};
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
        put(s, static_cast<int>(std::floor(ax)), static_cast<int>(std::floor(ay)), last.z, flat);
        return;
    }
    const double slope = (xmaj ? by - ay : bx - ax) / d;
    const int lo = std::max(static_cast<int>(std::ceil(m0 - 0.5)), xmaj ? s.sx0 : s.sy0);
    const int hi = std::min(static_cast<int>(std::ceil(m1 - 0.5)), (xmaj ? s.sx1 : s.sy1) + 1);
    for (int m = lo; m < hi; ++m) {
        const double along = m + 0.5 - m0;
        const int n = static_cast<int>(std::floor(n0 + along * slope));
        const double t = along / d;
        double c[4];
        for (int i = 0; i < 4; ++i) c[i] = s.iip ? a.c[i] + (b.c[i] - a.c[i]) * t : flat[i];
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
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const long long px = x * 16 + 8, py = y * 16 + 8;
            long long w[3];
            bool in = true;
            for (int i = 0; i < 3 && in; ++i) {
                w[i] = edge((i + 1) % 3, (i + 2) % 3, px, py);
                in = w[i] > 0 || (w[i] == 0 && tl[i]);
            }
            if (!in) continue;
            const double l[3] = {double(w[0]) / area, double(w[1]) / area, double(w[2]) / area};
            double c[4];
            for (int i = 0; i < 4; ++i)
                c[i] = s.iip ? p[0]->c[i] * l[0] + p[1]->c[i] * l[1] + p[2]->c[i] * l[2] : last.c[i];
            put(s, x, y, clamp_z(p[0]->z * l[0] + p[1]->z * l[1] + p[2]->z * l[2]), c);
        }
    }
}

void draw_sprite(const State& s, const Vertex& a, const Vertex& b) {
    const int xa = std::min(a.x, b.x) - s.ofx, xb = std::max(a.x, b.x) - s.ofx;
    const int ya = std::min(a.y, b.y) - s.ofy, yb = std::max(a.y, b.y) - s.ofy;
    const int x0 = std::max(ceil16(xa - 8), s.sx0), x1 = std::min(ceil16(xb - 8) - 1, s.sx1);
    const int y0 = std::max(ceil16(ya - 8), s.sy0), y1 = std::min(ceil16(yb - 8) - 1, s.sy1);
    const int col[4] = {b.c[0], b.c[1], b.c[2], b.c[3]};
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) plot(s, x, y, b.z, col);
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

void draw_reset() { Q() = Queue{}; }

}  // namespace ps2::gs
