// M3.4: display circuits (ps2/gs/display.h) and the frame-dump PNG encoder (recomp/png.h).
// PMODE circuit selection (none / 1 / 2 / both with ALP, pixel alpha and SLBG), DISPFB base,
// width, PSM decoding and DBX/DBY, DISPLAY size and MAGH/MAGV, SMODE2 interlaced frame mode,
// the resample to 640x448 (same size copied exactly, a stretched picture stays inside its value
// range, constants stay constant), and the PNG bytes: signature, IHDR, stored deflate blocks,
// CRC-32 / Adler-32 against published check values, determinism. Register layouts follow
// ps2sdk's gs_privileged.h GS_SET_* macros, written here independently of the code.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <initializer_list>
#include <vector>

#include "ps2/clock.h"
#include "ps2/gs.h"
#include "ps2/gs/display.h"
#include "ps2/gs/local_memory.h"
#include "recomp/png.h"

using namespace recomp;
namespace gs = ps2::gs;

namespace {

constexpr u32 kPmode = 0x12000000u, kSmode2 = 0x12000020u, kDispfb1 = 0x12000070u, kDisplay1 = 0x12000080u,
              kDispfb2 = 0x12000090u, kDisplay2 = 0x120000A0u, kBgcolor = 0x120000E0u;

struct Reset {
    Reset() { gs::reset(); }
    ~Reset() { gs::reset(); }
};

void priv(u32 addr, u64 v) { gs::mmio_write(nullptr, addr, 8, v); }

u64 pmode(u64 en1, u64 en2, u64 mmod, u64 amod, u64 slbg, u64 alp) {
    return en1 | en2 << 1 | 1ull << 2 | mmod << 5 | amod << 6 | slbg << 7 | alp << 8;
}
u64 dispfb(u64 fbp, u64 fbw, u64 psm, u64 dbx, u64 dby) { return fbp | fbw << 9 | psm << 15 | dbx << 32 | dby << 43; }
u64 display(u64 dx, u64 dy, u64 magh, u64 magv, u64 dw, u64 dh) {
    return dx | dy << 12 | magh << 23 | magv << 27 | dw << 32 | dh << 44;
}

/// gsKit's NTSC 640x448 setup: MAGH 3, DW 2559, DH 447 (docs/gskit-baseline.md).
u64 ntsc_display() { return display(636, 50, 3, 0, 2559, 447); }

const u8* px(const gs::Image& img, u32 x, u32 y) { return &img.rgb[(static_cast<std::size_t>(y) * img.width + x) * 3]; }
bool is_rgb(const gs::Image& img, u32 x, u32 y, u8 r, u8 g, u8 b) {
    const u8* p = px(img, x, y);
    return p[0] == r && p[1] == g && p[2] == b;
}

u32 be32(const u8* p) { return static_cast<u32>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

}  // namespace

TEST_CASE("gs display: no circuit enabled -> empty picture, black 640x448 frame") {
    Reset r;
    priv(kPmode, pmode(0, 0, 0, 0, 0, 0));
    priv(kBgcolor, 0x00FF00);
    CHECK(gs::display_native().width == 0);
    const gs::Image f = gs::display_frame();
    CHECK(f.width == 640);
    CHECK(f.height == 448);
    CHECK(f.rgb.size() == 640u * 448u * 3u);
    u32 lit = 0;
    for (const u8 v : f.rgb) lit += v != 0;
    CHECK(lit == 0);
}

TEST_CASE("gs display: circuit selection by PMODE EN1/EN2, DISPFB base and width") {
    Reset r;
    // Two buffers: circuit 1 at FBP 0, circuit 2 at FBP 70 (0x46 pages), both 640 wide CT32.
    gs::write_pixel(gs::PSMCT32, 0, 10, 5, 7, 0x000000FFu);        // red in buffer 1
    gs::write_pixel(gs::PSMCT32, 70 * 32, 10, 5, 7, 0x0000FF00u);  // green in buffer 2
    priv(kDispfb1, dispfb(0, 10, gs::PSMCT32, 0, 0));
    priv(kDispfb2, dispfb(70, 10, gs::PSMCT32, 0, 0));
    priv(kDisplay1, ntsc_display());
    priv(kDisplay2, ntsc_display());

    priv(kPmode, pmode(0, 1, 0, 1, 0, 0x80));  // gsKit: circuit 2 only
    gs::Image n = gs::display_native();
    CHECK(n.width == 640);
    CHECK(n.height == 448);
    CHECK(is_rgb(n, 5, 7, 0, 0xFF, 0));
    CHECK(is_rgb(n, 6, 7, 0, 0, 0));
    // Same size as the frame: the frame is an exact copy.
    CHECK(gs::display_frame().rgb == n.rgb);

    priv(kPmode, pmode(1, 0, 1, 0, 0, 0xFF));
    n = gs::display_native();
    CHECK(is_rgb(n, 5, 7, 0xFF, 0, 0));

    // FBW picks the page grid: (0,32) of a 128-wide buffer is page 2, which a 640-wide buffer
    // (FBW 10) shows at (128,0).
    gs::write_pixel(gs::PSMCT32, 0, 2, 0, 32, 0x00FFFFFFu);
    n = gs::display_native();
    CHECK(is_rgb(n, 128, 0, 0xFF, 0xFF, 0xFF));
    priv(kDispfb1, dispfb(0, 2, gs::PSMCT32, 0, 0));
    n = gs::display_native();
    CHECK(is_rgb(n, 0, 32, 0xFF, 0xFF, 0xFF));
}

TEST_CASE("gs display: DBX/DBY offset, 16-bit and 24-bit decoding") {
    Reset r;
    priv(kPmode, pmode(1, 0, 1, 0, 0, 0xFF));
    priv(kDisplay1, display(0, 0, 3, 0, 4 * 64 - 1, 31));  // 64x32 picture
    gs::write_pixel(gs::PSMCT32, 0, 1, 3, 2, 0x00123456u);
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT32, 3, 2));
    gs::Image n = gs::display_native();
    CHECK(n.width == 64);
    CHECK(n.height == 32);
    CHECK(is_rgb(n, 0, 0, 0x56, 0x34, 0x12));
    // DBX/DBY wrap at 2048.
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT32, 2047, 0));
    gs::write_pixel(gs::PSMCT32, 0, 1, 2047, 0, 0x0000AA00u);
    n = gs::display_native();
    CHECK(is_rgb(n, 0, 0, 0, 0xAA, 0));
    CHECK(is_rgb(n, 4, 2, 0x56, 0x34, 0x12));  // x 2047 + 4 -> 3

    // PSMCT16: 5 bits per channel, c << 3.
    gs::vram_reset();
    gs::write_pixel(gs::PSMCT16, 0, 1, 1, 1, 0x801Fu);                       // red 31, alpha bit
    gs::write_pixel(gs::PSMCT16, 0, 1, 2, 1, (0x10u << 5) | (0x01u << 10));  // green 16, blue 1
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT16, 0, 0));
    n = gs::display_native();
    CHECK(is_rgb(n, 1, 1, 0xF8, 0, 0));
    CHECK(is_rgb(n, 2, 1, 0, 0x80, 0x08));
    // PSMCT16S uses its own block arrangement: the same pixel through CT16S addressing.
    gs::vram_reset();
    gs::write_pixel(gs::PSMCT16S, 0, 1, 40, 20, 0x7C00u);  // blue 31
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT16S, 0, 0));
    n = gs::display_native();
    CHECK(is_rgb(n, 40, 20, 0, 0, 0xF8));
    // PSMCT24: the top byte is ignored.
    gs::vram_reset();
    gs::write_pixel(gs::PSMCT32, 0, 1, 9, 9, 0xFF010203u);
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT24, 0, 0));
    n = gs::display_native();
    CHECK(is_rgb(n, 9, 9, 0x03, 0x02, 0x01));
}

TEST_CASE("gs display: DISPLAY magnification and interlaced frame mode") {
    Reset r;
    priv(kPmode, pmode(0, 1, 0, 0, 0, 0));
    priv(kDispfb2, dispfb(0, 8, gs::PSMCT32, 0, 0));
    // ps2sdk graph's 512x448: DW 2559 with MAGH 4 -> 512 pixels.
    priv(kDisplay2, display(0, 0, 4, 0, 2559, 447));
    gs::DisplayRect rc = gs::display_rect(1);
    CHECK(rc.w == 512);
    CHECK(rc.h == 448);
    // MAGV 1: DH 447 -> 224 lines. DX/DY in VCK/lines divided by the magnification.
    priv(kDisplay2, display(652, 50, 3, 1, 2559, 447));
    rc = gs::display_rect(1);
    CHECK(rc.w == 640);
    CHECK(rc.h == 224);
    CHECK(rc.x == 163);
    CHECK(rc.y == 25);
    // SMODE2 INT + FFMD (interlaced, frame mode): half the lines.
    priv(kDisplay2, display(0, 40, 3, 0, 2559, 447));
    priv(kSmode2, 3);
    rc = gs::display_rect(1);
    CHECK(rc.h == 224);
    CHECK(rc.y == 20);
    priv(kSmode2, 1);  // INT only (field mode): all lines
    CHECK(gs::display_rect(1).h == 448);
    // DH above 640: Play! halves it (NTSC keeps that); 720p / 1080i keep their own line count
    // (gsKit hires: 1280x720 DH 719, 1920x540 interlaced frame mode DH 1079).
    priv(kSmode2, 0);
    priv(kDisplay2, display(0, 0, 0, 0, 1279, 719));
    CHECK(gs::display_rect(1).h == 360);
    ps2::clock::set_video_mode(0, 0x52);
    CHECK(gs::display_rect(1).h == 720);
    ps2::clock::set_video_mode(0, 0x51);
    priv(kSmode2, 3);
    priv(kDisplay2, display(0, 0, 0, 0, 1919, 1079));
    CHECK(gs::display_rect(1).h == 540);
    ps2::clock::reset();
    CHECK(gs::display_rect(1).h == 270);
    // A 512-wide picture is stretched to 640: a vertical stripe stays inside its range and
    // constant areas stay constant.
    priv(kSmode2, 0);
    priv(kDisplay2, display(0, 0, 4, 0, 2559, 447));
    for (u32 y = 0; y < 448; ++y)
        for (u32 x = 0; x < 512; ++x) gs::write_pixel(gs::PSMCT32, 0, 8, x, y, x < 256 ? 0x00FFFFFFu : 0x00202020u);
    const gs::Image f = gs::display_frame();
    CHECK(f.width == 640);
    CHECK(is_rgb(f, 0, 0, 0xFF, 0xFF, 0xFF));
    CHECK(is_rgb(f, 300, 100, 0xFF, 0xFF, 0xFF));
    CHECK(is_rgb(f, 330, 100, 0x20, 0x20, 0x20));
    CHECK(is_rgb(f, 639, 447, 0x20, 0x20, 0x20));
    const u8 edge = px(f, 320, 10)[0];
    CHECK(edge >= 0x20);
    CHECK(edge <= 0xFF);
}

TEST_CASE("gs display: both circuits blend circuit 1 over circuit 2 or BGCOLOR") {
    Reset r;
    gs::write_pixel(gs::PSMCT32, 0, 1, 0, 0, 0x800000FFu);       // circuit 1: red, alpha 0x80
    gs::write_pixel(gs::PSMCT32, 32 * 32, 1, 0, 0, 0x0000FF00u);  // circuit 2: green
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT32, 0, 0));
    priv(kDispfb2, dispfb(32, 1, gs::PSMCT32, 0, 0));
    priv(kDisplay1, display(0, 0, 3, 0, 255, 31));
    priv(kDisplay2, display(0, 0, 3, 0, 255, 31));
    priv(kBgcolor, 0x0000FFu << 16);  // blue
    priv(kPmode, pmode(1, 1, 1, 0, 0, 0xFF));
    CHECK(is_rgb(gs::display_native(), 0, 0, 0xFF, 0, 0));
    priv(kPmode, pmode(1, 1, 1, 0, 0, 0));
    CHECK(is_rgb(gs::display_native(), 0, 0, 0, 0xFF, 0));
    priv(kPmode, pmode(1, 1, 1, 0, 1, 0));  // SLBG: background instead of circuit 2
    CHECK(is_rgb(gs::display_native(), 0, 0, 0, 0, 0xFF));
    priv(kPmode, pmode(1, 1, 0, 0, 0, 0));  // MMOD 0: circuit 1's alpha 0x80 = opaque
    CHECK(is_rgb(gs::display_native(), 0, 0, 0xFF, 0, 0));
    priv(kPmode, pmode(1, 1, 1, 0, 0, 0x80));  // ALP 0x80 of 255: an even mix
    const gs::Image n = gs::display_native();
    CHECK(px(n, 0, 0)[0] == 0x80);
    CHECK(px(n, 0, 0)[1] == 0x7F);
    // Circuit 2 offset by 8 pixels: the canvas spans both rectangles.
    priv(kDisplay2, display(32, 0, 3, 0, 255, 31));
    const gs::Image m = gs::display_native();
    CHECK(m.width == 72);
    CHECK(m.height == 32);
}

TEST_CASE("gs display: resample copies a same-size image and keeps constants") {
    gs::Image img;
    img.width = 3;
    img.height = 2;
    img.rgb = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18};
    CHECK(gs::resample(img, 3, 2).rgb == img.rgb);
    gs::Image flat;
    flat.width = 5;
    flat.height = 7;
    flat.rgb.assign(5 * 7 * 3, 77);
    const gs::Image big = gs::resample(flat, 640, 448);
    u32 off = 0;
    for (const u8 v : big.rgb) off += v != 77;
    CHECK(off == 0);
    // 2 -> 4 pixels: centres map to 0.25-pixel steps; ends clamp.
    gs::Image two;
    two.width = 2;
    two.height = 1;
    two.rgb = {0, 0, 0, 200, 200, 200};
    const gs::Image four = gs::resample(two, 4, 1);
    CHECK(four.rgb[0] == 0);
    CHECK(four.rgb[3] == 50);
    CHECK(four.rgb[6] == 150);
    CHECK(four.rgb[9] == 200);
}

TEST_CASE("png: CRC-32 and Adler-32 check values") {
    const char* s = "123456789";
    CHECK(rt::png_crc32(reinterpret_cast<const u8*>(s), 9) == 0xCBF43926u);
    CHECK(rt::png_adler32(reinterpret_cast<const u8*>("Wikipedia"), 9) == 0x11E60398u);
}

TEST_CASE("png: stored-deflate RGB file, byte for byte deterministic, pixels recoverable") {
    for (const u32 w : {2u, 200u}) {  // 200x200: several 65535-byte stored blocks
        CAPTURE(w);
        const u32 h = w;
        std::vector<u8> rgb(static_cast<std::size_t>(w) * h * 3);
        for (std::size_t i = 0; i < rgb.size(); ++i) rgb[i] = static_cast<u8>(i * 7 + 3);
        const std::vector<u8> a = rt::png_encode_rgb(w, h, rgb.data());
        CHECK(a == rt::png_encode_rgb(w, h, rgb.data()));
        const u8 sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        REQUIRE(a.size() > 8 + 25 + 12 + 12);
        CHECK(std::memcmp(a.data(), sig, 8) == 0);
        // IHDR
        CHECK(be32(&a[8]) == 13);
        CHECK(std::memcmp(&a[12], "IHDR", 4) == 0);
        CHECK(be32(&a[16]) == w);
        CHECK(be32(&a[20]) == h);
        CHECK(a[24] == 8);
        CHECK(a[25] == 2);
        CHECK(be32(&a[29]) == rt::png_crc32(&a[12], 17));
        // IDAT
        const std::size_t idat = 33;
        const u32 len = be32(&a[idat]);
        CHECK(std::memcmp(&a[idat + 4], "IDAT", 4) == 0);
        CHECK(be32(&a[idat + 8 + len]) == rt::png_crc32(&a[idat + 4], len + 4));
        // IEND closes the file.
        CHECK(a.size() == idat + 12 + len + 12);
        CHECK(std::memcmp(&a[a.size() - 8], "IEND", 4) == 0);
        // Inflate the stored blocks and compare with filter-0 scanlines.
        const u8* z = &a[idat + 8];
        CHECK(z[0] == 0x78);
        CHECK((z[0] * 256u + z[1]) % 31u == 0);
        std::vector<u8> raw;
        std::size_t pos = 2;
        bool last = false;
        while (!last && pos + 5 <= len) {
            last = z[pos] & 1u;
            CHECK((z[pos] >> 1) == 0);  // BTYPE stored
            const u32 n = z[pos + 1] | z[pos + 2] << 8;
            const u32 nn = z[pos + 3] | z[pos + 4] << 8;
            CHECK((n ^ nn) == 0xFFFFu);
            raw.insert(raw.end(), z + pos + 5, z + pos + 5 + n);
            pos += 5 + n;
        }
        CHECK(last);
        CHECK(pos + 4 == len);
        CHECK(be32(z + pos) == rt::png_adler32(raw.data(), raw.size()));
        std::vector<u8> expect;
        for (u32 y = 0; y < h; ++y) {
            expect.push_back(0);
            expect.insert(expect.end(), rgb.begin() + static_cast<std::ptrdiff_t>(y * w * 3),
                          rgb.begin() + static_cast<std::ptrdiff_t>((y + 1) * w * 3));
        }
        CHECK(raw == expect);
    }
}

TEST_CASE("gs display: per-scanline latch assembles a field while HSINT is unmasked (rule 4)") {
    Reset r;
    namespace clock = ps2::clock;
    priv(kPmode, pmode(1, 0, 0, 0, 0, 0));
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT32, 0, 0));
    priv(kDisplay1, display(0, 10, 0, 0, 63, 15));  // 64 x 16, row j scanned at line 10 + j
    auto fill = [](u32 rgba) {
        for (u32 y = 0; y < 16; ++y) gs::write_pixel(gs::PSMCT32, 0, 1, 3, y, rgba);
    };
    const u64 f = 3, start = clock::vblank_start_cycle(f), base = clock::gs_hsints(start);
    const u64 line15 = clock::gs_hsint_cycle(base + 15);  // rows 0..5 have started by then
    auto run = [&](u64 imr) {
        gs::set_imr(imr);
        fill(0x000000FFu);                                // red
        gs::latch_flush(start);                           // (field 3 begins)
        gs::latch_flush(line15);
        fill(0x0000FF00u);                                // the beam passed rows 0..5: green from here
        gs::latch_flush(clock::vblank_start_cycle(f + 1));
        return gs::display_native();
    };
    const gs::Image masked = run(0xFF00);
    CHECK(is_rgb(masked, 3, 0, 0, 255, 0));  // snapshot: all green
    CHECK(is_rgb(masked, 3, 15, 0, 255, 0));
    gs::reset();
    priv(kPmode, pmode(1, 0, 0, 0, 0, 0));
    priv(kDispfb1, dispfb(0, 1, gs::PSMCT32, 0, 0));
    priv(kDisplay1, display(0, 10, 0, 0, 63, 15));
    const gs::Image img = run(0xFF00 & ~0x400u);       // HSMSK clear
    CHECK(is_rgb(img, 3, 0, 255, 0, 0));
    CHECK(is_rgb(img, 3, 5, 255, 0, 0));
    CHECK(is_rgb(img, 3, 6, 0, 255, 0));
    CHECK(is_rgb(img, 3, 15, 0, 255, 0));
}
