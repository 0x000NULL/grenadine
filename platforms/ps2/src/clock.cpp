// The virtual clock and the video mode table (ps2/clock.h).
#include "ps2/clock.h"

#include <vector>

namespace ps2::clock {

namespace {

// Field rates are the nominal ones of the standards (VESA for VGA); the 60 Hz family of the
// consumer modes is 60000/1001. The VBLANK length is total lines - active lines, in half lines.
// crt_w/crt_h follow Play!'s CGSHandler::GetCrtWidth/GetCrtHeight: 640x448 NTSC (and every mode
// Play! does not know: its switch falls through to NTSC), 640x512 PAL, 640x480 VGA 640@60/75,
// 720x480 480p.
constexpr VideoMode kModes[] = {
    {0x02, "NTSC", 60000, 1001, 525, 44, 640, 448},
    {0x03, "PAL", 50, 1, 625, 50, 640, 512},
    {0x1A, "VGA 640x480@60", 60000, 1001, 1050, 90, 640, 480},
    {0x1B, "VGA 640x480@72", 72809, 1000, 1040, 80, 640, 448},
    {0x1C, "VGA 640x480@75", 75, 1, 1000, 40, 640, 480},
    {0x1D, "VGA 640x480@85", 85008, 1000, 1018, 58, 640, 448},
    {0x2A, "VGA 800x600@56", 56250, 1000, 1250, 50, 640, 448},
    {0x2B, "VGA 800x600@60", 60317, 1000, 1256, 56, 640, 448},
    {0x2C, "VGA 800x600@72", 72188, 1000, 1332, 132, 640, 448},
    {0x2D, "VGA 800x600@75", 75, 1, 1250, 50, 640, 448},
    {0x2E, "VGA 800x600@85", 85061, 1000, 1262, 62, 640, 448},
    {0x3B, "VGA 1024x768@60", 60004, 1000, 1612, 76, 640, 448},
    {0x3C, "VGA 1024x768@70", 70069, 1000, 1612, 76, 640, 448},
    {0x3D, "VGA 1024x768@75", 75029, 1000, 1600, 64, 640, 448},
    {0x3E, "VGA 1024x768@85", 84997, 1000, 1616, 80, 640, 448},
    {0x4A, "VGA 1280x1024@60", 60020, 1000, 2132, 84, 640, 448},
    {0x4B, "VGA 1280x1024@75", 75025, 1000, 2132, 84, 640, 448},
    {0x50, "480p", 60000, 1001, 1050, 90, 720, 480},
    {0x51, "1080i", 60000, 1001, 1125, 45, 640, 448},
    {0x52, "720p", 60000, 1001, 1500, 60, 640, 448},
    {0x53, "576p", 50, 1, 1250, 98, 640, 448},
    {0x72, "DVD NTSC", 60000, 1001, 525, 44, 640, 448},
    {0x73, "DVD PAL", 50, 1, 625, 50, 640, 512},
    {0x74, "DVD 480p", 60000, 1001, 1050, 90, 720, 480},
};

/// One stretch of constant timing, starting at EE cycle c0 with the counts reached by then.
struct Seg {
    u64 c0 = 0;
    u64 v0 = 0;   // VBLANK starts
    u64 e0 = 0;   // VBLANK ends
    u64 h0 = 0;   // H lines
    u64 s0 = 0;   // GS HSINTs
    u64 field_num = 24600576u, field_den = 5u;  // EE cycles per field
    u64 hl_num = 24600576u, hl_den = 2625u;     // EE cycles per half line
    u64 line_num = 49201152u, line_den = 2625u; // EE cycles per line
    u64 half_lines = 525, vblank_half_lines = 44;
    u64 lines = 262;  // HSINTs per field
};

struct State {
    std::vector<Seg> segs;
    u32 code = 0x02;
    State() { segs.emplace_back(); }
};

State& S() {
    static State s;
    return s;
}

const Seg& at(u64 c) {
    const std::vector<Seg>& v = S().segs;
    std::size_t i = v.size() - 1;
    while (i > 0 && v[i].c0 > c) --i;
    return v[i];
}

Seg make_seg(const VideoMode& m) {
    Seg s;
    s.field_num = kEeHz * m.hz_den;
    s.field_den = m.hz_num;
    s.half_lines = m.half_lines;
    s.vblank_half_lines = m.vblank_half_lines;
    s.hl_num = s.field_num;
    s.hl_den = s.field_den * m.half_lines;
    s.line_num = 2 * s.field_num;
    s.line_den = s.field_den * m.half_lines;
    s.lines = (m.half_lines - 1) / 2;
    return s;
}

/// First cycle (relative to the segment start) of field f of the segment (f = 0: the start).
u64 field_rel(const Seg& s, u64 f) { return f == 0 ? 0 : mul_div_ceil(f, s.field_num, s.field_den); }

u64 vblank_ends_in(const Seg& s, u64 rel) {
    const u64 h = mul_div_floor(rel, s.hl_den, s.hl_num);  // half lines elapsed
    return h < s.vblank_half_lines + s.half_lines ? 0 : (h - s.vblank_half_lines) / s.half_lines;
}

u64 hsints_in(const Seg& s, u64 rel) {
    const u64 f = mul_div_floor(rel, s.field_den, s.field_num);
    const u64 e = mul_div_floor(rel - field_rel(s, f), s.line_den, s.line_num);
    return f * s.lines + (e < s.lines ? e : s.lines);
}

}  // namespace

const VideoMode& video_mode_for(u32 code, bool* known) {
    for (const VideoMode& m : kModes) {
        if (m.code == code) {
            if (known) *known = true;
            return m;
        }
    }
    if (known) *known = false;
    return kModes[0];
}

u32 video_mode_code() { return S().code; }
const VideoMode& video_mode() { return video_mode_for(S().code); }

void set_video_mode(u64 now, u32 code) {
    State& st = S();
    bool known = false;
    const VideoMode& m = video_mode_for(code, &known);
    st.code = m.code;
    Seg next = make_seg(m);
    const Seg& cur = st.segs.back();
    // the same field period as a rational (NTSC is stored reduced, 24600576 / 5)
    if (static_cast<u128x>(next.field_num) * cur.field_den == static_cast<u128x>(cur.field_num) * next.field_den &&
        next.half_lines == cur.half_lines && next.vblank_half_lines == cur.vblank_half_lines)
        return;
    if (now < cur.c0) now = cur.c0;
    next.c0 = now;
    next.v0 = vblank_starts(now);
    next.e0 = vblank_ends(now);
    next.h0 = hlines(now);
    next.s0 = gs_hsints(now);
    st.segs.push_back(next);
}

void reset() {
    State& st = S();
    st.segs.assign(1, Seg{});
    st.code = 0x02;
}

u64 lines_per_field() { return S().segs.back().lines; }

u64 vblank_starts(u64 c) {
    const Seg& s = at(c);
    return s.v0 + mul_div_floor(c - s.c0, s.field_den, s.field_num);
}

u64 vblank_start_cycle(u64 k) {
    const std::vector<Seg>& v = S().segs;
    std::size_t i = v.size() - 1;
    while (i > 0 && v[i].v0 >= k) --i;
    const Seg& s = v[i];
    if (k <= s.v0) return s.c0;
    const u64 rel = mul_div_ceil(k - s.v0, s.field_num, s.field_den);
    return rel > kNever - s.c0 ? kNever : s.c0 + rel;
}

u64 vblank_ends(u64 c) {
    const Seg& s = at(c);
    return s.e0 + vblank_ends_in(s, c - s.c0);
}

u64 vblank_end_cycle(u64 k) {
    const std::vector<Seg>& v = S().segs;
    std::size_t i = v.size() - 1;
    while (i > 0 && v[i].e0 >= k) --i;
    const Seg& s = v[i];
    if (k <= s.e0) return s.c0;
    const u64 hl = (k - s.e0) * s.half_lines + s.vblank_half_lines;
    const u64 rel = mul_div_ceil(hl, s.hl_num, s.hl_den);
    return rel > kNever - s.c0 ? kNever : s.c0 + rel;
}

u64 hlines(u64 c) {
    const Seg& s = at(c);
    return s.h0 + mul_div_floor(c - s.c0, s.line_den, s.line_num);
}

u64 hline_cycle(u64 t) {
    const std::vector<Seg>& v = S().segs;
    std::size_t i = v.size() - 1;
    while (i > 0 && v[i].h0 >= t) --i;
    const Seg& s = v[i];
    if (t <= s.h0) return s.c0;
    const u64 rel = mul_div_ceil(t - s.h0, s.line_num, s.line_den);
    return rel > kNever - s.c0 ? kNever : s.c0 + rel;
}

u64 gs_hsints(u64 c) {
    const Seg& s = at(c);
    return s.s0 + hsints_in(s, c - s.c0);
}

u64 gs_hsint_cycle(u64 n) {
    const std::vector<Seg>& v = S().segs;
    std::size_t i = v.size() - 1;
    while (i > 0 && v[i].s0 >= n) --i;
    const Seg& s = v[i];
    if (n <= s.s0) return s.c0;
    const u64 m = n - s.s0 - 1;
    const u64 f = m / s.lines, j = m % s.lines + 1;
    const u64 rel = field_rel(s, f) + mul_div_ceil(j, s.line_num, s.line_den);
    return rel > kNever - s.c0 ? kNever : s.c0 + rel;
}

}  // namespace ps2::clock
