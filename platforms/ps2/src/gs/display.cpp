// GS display circuits (ps2/gs/display.h).
#include "ps2/gs/display.h"

#include <algorithm>
#include <cstdio>

#include "ps2/clock.h"
#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

namespace ps2::gs {

namespace {

// Privileged register indices (address - 0x12000000) / 16.
constexpr u32 kPmode = 0, kSmode2 = 2, kDispfb1 = 7, kDisplay1 = 8, kDispfb2 = 9, kDisplay2 = 10, kBgcolor = 14;

struct Rgba {
    u32 r = 0, g = 0, b = 0, a = 0;
};

struct Picture {
    DisplayRect rect;
    std::vector<Rgba> px;  // rect.w * rect.h
};

Rgba decode(u32 psm, u32 v) {
    switch (psm) {
    case PSMCT24:
        return {v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, 0x80u};
    case PSMCT16:
    case PSMCT16S:
        return {(v & 0x1Fu) << 3, ((v >> 5) & 0x1Fu) << 3, ((v >> 10) & 0x1Fu) << 3, (v & 0x8000u) ? 0x80u : 0u};
    default:
        return {v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24};
    }
}

u32 display_psm(u32 psm) {
    switch (psm) {
    case PSMCT32: case PSMCT24: case PSMCT16: case PSMCT16S:
        return psm;
    default: {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "gs: DISPFB PSM 0x%02x is not a display format; read as PSMCT32\n", psm);
        }
        return PSMCT32;
    }
    }
}

// ---- per-scanline latch (display.h rule 4)
struct Rows {
    DisplayRect rect;
    std::vector<Rgba> px;  // rows * rect.w, the rows read out so far
    u32 rows = 0;
};
struct FieldLatch {
    Rows c[2];
    bool active = false;  // at least one row was read out at its scan line
    bool broken = false;  // the display rectangle changed mid-field: the field falls back to a snapshot
};
struct LatchState {
    u64 field = 0;  // VBLANK count at the start of `cur`
    FieldLatch cur, done;
};
LatchState& L() {
    static LatchState s;
    return s;
}
constexpr u64 kImrHsmsk = 1u << 10;

void read_row(u32 circuit, const DisplayRect& r, u32 j, Rgba* out) {
    const u64 fb = priv_reg(circuit == 0 ? kDispfb1 : kDispfb2);
    const u32 bp = (static_cast<u32>(fb) & 0x1FFu) * 32u;
    const u32 bw = static_cast<u32>(fb >> 9) & 0x3Fu;
    const u32 psm = display_psm(static_cast<u32>(fb >> 15) & 0x1Fu);
    const u32 dbx = static_cast<u32>(fb >> 32) & 0x7FFu;
    const u32 dby = static_cast<u32>(fb >> 43) & 0x7FFu;
    for (u32 i = 0; i < r.w; ++i) out[i] = decode(psm, read_pixel(psm, bp, bw, (dbx + i) & 2047u, (dby + j) & 2047u));
}

/// Field line (counted like HSINTs from the VBLANK start) at which the CRTC starts scanning row j:
/// DY (halved when interlaced, as gsKit's `iYStart`) + j * (MAGV + 1).
u64 row_line(u32 circuit, u32 j) {
    const u64 d = priv_reg(circuit == 0 ? kDisplay1 : kDisplay2);
    const u64 dy = (d >> 12) & 0x7FFu, magv = (d >> 27) & 3u;
    return ((priv_reg(kSmode2) & 1u) ? dy / 2 : dy) + j * (magv + 1);
}

/// Reads out the rows of both circuits whose scan line is <= `lines` (all of them for ~0).
void latch_rows(FieldLatch& f, u64 lines) {
    if (f.broken) return;
    const u64 pmode = priv_reg(kPmode);
    for (u32 c = 0; c < 2; ++c) {
        if (!((pmode >> c) & 1u)) continue;
        Rows& s = f.c[c];
        const DisplayRect r = display_rect(c);
        if (s.rows == 0) {
            if (row_line(c, 0) > lines) continue;  // the beam has not reached the picture yet
            s.rect = r;
            s.px.assign(static_cast<std::size_t>(r.w) * r.h, Rgba{});
        } else if (r.x != s.rect.x || r.y != s.rect.y || r.w != s.rect.w || r.h != s.rect.h) {
            f.broken = true;
            return;
        }
        for (; s.rows < r.h && row_line(c, s.rows) <= lines; ++s.rows) {
            read_row(c, r, s.rows, &s.px[static_cast<std::size_t>(s.rows) * r.w]);
            f.active = true;
        }
    }
}

Picture read_circuit(u32 circuit) {
    Picture p;
    p.rect = display_rect(circuit);
    p.px.resize(static_cast<std::size_t>(p.rect.w) * p.rect.h);
    const FieldLatch& d = L().done;
    const Rows& s = d.c[circuit];
    const bool latched = d.active && !d.broken && s.rows && s.rect.x == p.rect.x && s.rect.y == p.rect.y &&
                         s.rect.w == p.rect.w && s.rect.h == p.rect.h;
    for (u32 j = 0; j < p.rect.h; ++j) {
        Rgba* row = &p.px[static_cast<std::size_t>(j) * p.rect.w];
        if (latched && j < s.rows) std::copy_n(&s.px[static_cast<std::size_t>(j) * p.rect.w], p.rect.w, row);
        else read_row(circuit, p.rect, j, row);
    }
    return p;
}

Image to_image(const Picture& p) {
    Image img;
    img.width = p.rect.w;
    img.height = p.rect.h;
    img.rgb.resize(p.px.size() * 3);
    for (std::size_t k = 0; k < p.px.size(); ++k) {
        img.rgb[3 * k] = static_cast<u8>(p.px[k].r);
        img.rgb[3 * k + 1] = static_cast<u8>(p.px[k].g);
        img.rgb[3 * k + 2] = static_cast<u8>(p.px[k].b);
    }
    return img;
}

/// Resampling weights for one axis: source index i0/i1 and the weight of i1 as rem / den.
struct Tap {
    u32 i0, i1;
    u64 rem;
};

std::vector<Tap> taps(u32 n, u32 m) {
    std::vector<Tap> t(m);
    const u64 den = 2ull * m;
    for (u32 k = 0; k < m; ++k) {
        const s64 num = static_cast<s64>(2ull * k + 1) * n - static_cast<s64>(m);  // position * 2m
        u64 i0 = 0, rem = 0;
        if (num > 0) {
            i0 = static_cast<u64>(num) / den;
            rem = static_cast<u64>(num) % den;
        }
        if (i0 >= n - 1) {
            i0 = n - 1;
            rem = 0;
        }
        t[k] = {static_cast<u32>(i0), static_cast<u32>(std::min<u64>(i0 + 1, n - 1)), rem};
    }
    return t;
}

}  // namespace

DisplayRect display_rect(u32 circuit) {
    const u64 d = priv_reg(circuit == 0 ? kDisplay1 : kDisplay2);
    const u32 dx = static_cast<u32>(d) & 0xFFFu;
    const u32 dy = static_cast<u32>(d >> 12) & 0x7FFu;
    const u32 magh = static_cast<u32>(d >> 23) & 0xFu;
    const u32 magv = static_cast<u32>(d >> 27) & 0x3u;
    const u32 dw = static_cast<u32>(d >> 32) & 0xFFFu;
    const u32 dh = static_cast<u32>(d >> 44) & 0x7FFu;
    DisplayRect r;
    r.x = dx / (magh + 1);
    r.y = dy / (magv + 1);
    r.w = (dw + 1) / (magh + 1);
    r.h = (dh + 1) / (magv + 1);
    // Play!'s "huge DH" halving, but never below the mode's own frame lines (720p 720, 1080i 1080,
    // VGA 1280x1024 1024): gsKit's hires modes set DH to exactly that (diag-c).
    const clock::VideoMode& m = clock::video_mode();
    const u32 frame_lines = (m.half_lines - m.vblank_half_lines) / ((m.half_lines & 1u) ? 1u : 2u);
    if (r.h > std::max(640u, frame_lines)) r.h /= 2;
    const u64 smode2 = priv_reg(kSmode2);
    if ((smode2 & 1u) && (smode2 & 2u)) {
        r.y /= 2;
        r.h /= 2;
    }
    return r;
}

void latch_flush(u64 cycle) {
    LatchState& s = L();
    const bool masked = (imr() & kImrHsmsk) != 0;
    if (masked && !s.cur.active && !s.done.active) return;  // the common case: nothing to track
    const u64 f = clock::vblank_starts(cycle);
    if (f < s.field) return;  // a stale timestamp
    if (f != s.field) {  // the field ended: read out its remaining rows and publish it
        if (s.cur.active) {
            latch_rows(s.cur, ~0ull);
            s.done = std::move(s.cur);
        } else {
            s.done = {};
        }
        s.cur = {};
        s.field = f;
    }
    if (masked) return;
    const u64 base = f ? clock::gs_hsints(clock::vblank_start_cycle(f)) : 0;
    latch_rows(s.cur, clock::gs_hsints(cycle) - base);
}

void latch_reset() { L() = LatchState{}; }

Image display_native() {
    const u64 pmode = priv_reg(kPmode);
    const bool en1 = pmode & 1u, en2 = pmode & 2u;
    if (!en1 && !en2) return {};
    if (en1 != en2) return to_image(read_circuit(en1 ? 0 : 1));

    const Picture c1 = read_circuit(0), c2 = read_circuit(1);
    const bool mmod = (pmode >> 5) & 1u, slbg = (pmode >> 7) & 1u;
    const u32 alp = static_cast<u32>(pmode >> 8) & 0xFFu;
    const u64 bg = priv_reg(kBgcolor);
    const Rgba bgc{static_cast<u32>(bg) & 0xFFu, static_cast<u32>(bg >> 8) & 0xFFu, static_cast<u32>(bg >> 16) & 0xFFu, 0};

    const u32 ox = std::min(c1.rect.x, c2.rect.x), oy = std::min(c1.rect.y, c2.rect.y);
    Image img;
    img.width = std::max(c1.rect.x + c1.rect.w, c2.rect.x + c2.rect.w) - ox;
    img.height = std::max(c1.rect.y + c1.rect.h, c2.rect.y + c2.rect.h) - oy;
    img.rgb.assign(static_cast<std::size_t>(img.width) * img.height * 3, 0);
    auto at = [](const Picture& p, u32 x, u32 y, Rgba& out) {
        if (x < p.rect.x || y < p.rect.y) return false;
        const u32 i = x - p.rect.x, j = y - p.rect.y;
        if (i >= p.rect.w || j >= p.rect.h) return false;
        out = p.px[static_cast<std::size_t>(j) * p.rect.w + i];
        return true;
    };
    for (u32 y = 0; y < img.height; ++y) {
        for (u32 x = 0; x < img.width; ++x) {
            Rgba lower{}, upper{};
            if (slbg) lower = bgc;
            else (void)at(c2, x + ox, y + oy, lower);
            Rgba out = lower;
            if (at(c1, x + ox, y + oy, upper)) {
                const u32 a = mmod ? alp : std::min(2u * upper.a, 255u);
                out.r = (upper.r * a + lower.r * (255 - a) + 127) / 255;
                out.g = (upper.g * a + lower.g * (255 - a) + 127) / 255;
                out.b = (upper.b * a + lower.b * (255 - a) + 127) / 255;
            }
            u8* o = &img.rgb[(static_cast<std::size_t>(y) * img.width + x) * 3];
            o[0] = static_cast<u8>(out.r);
            o[1] = static_cast<u8>(out.g);
            o[2] = static_cast<u8>(out.b);
        }
    }
    return img;
}

Image resample(const Image& src, u32 width, u32 height) {
    Image out;
    out.width = width;
    out.height = height;
    out.rgb.assign(static_cast<std::size_t>(width) * height * 3, 0);
    if (src.width == 0 || src.height == 0 || width == 0 || height == 0) return out;
    const std::vector<Tap> tx = taps(src.width, width), ty = taps(src.height, height);
    const u64 dx = 2ull * width, dy = 2ull * height, d = dx * dy;
    for (u32 y = 0; y < height; ++y) {
        const Tap& v = ty[y];
        const u8* r0 = &src.rgb[static_cast<std::size_t>(v.i0) * src.width * 3];
        const u8* r1 = &src.rgb[static_cast<std::size_t>(v.i1) * src.width * 3];
        for (u32 x = 0; x < width; ++x) {
            const Tap& h = tx[x];
            const u64 w00 = (dx - h.rem) * (dy - v.rem), w10 = h.rem * (dy - v.rem);
            const u64 w01 = (dx - h.rem) * v.rem, w11 = h.rem * v.rem;
            u8* o = &out.rgb[(static_cast<std::size_t>(y) * width + x) * 3];
            for (u32 c = 0; c < 3; ++c) {
                const u64 s = r0[3 * h.i0 + c] * w00 + r0[3 * h.i1 + c] * w10 + r1[3 * h.i0 + c] * w01 +
                              r1[3 * h.i1 + c] * w11;
                o[c] = static_cast<u8>((s + d / 2) / d);
            }
        }
    }
    return out;
}

Image display_frame() {
    const clock::VideoMode& m = clock::video_mode();
    return resample(display_native(), m.crt_w, m.crt_h);
}

}  // namespace ps2::gs
