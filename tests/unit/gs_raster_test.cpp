// M3.5a: the untextured rasterizer (ps2/gs/draw.h), driven through gs::gp_write like a GIF packet.
// Small per-feature pixel tests on a 64x64 PSMCT32 frame at block 0 (Z buffer at page 8): the
// top-left rule (two triangles sharing an edge, additive blend: a gap reads 0, an overlap 2x),
// sprite coverage, scissor, flat/gouraud colour, each ZTST, FBMSK, blend equation + COLCLAMP,
// alpha-test fail modes, the dither matrix, strip/fan/XYZ3 assembly, XYOFFSET, points and lines.
// Expected values are worked out by hand from ps2tek's register descriptions.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

using namespace recomp;
namespace gs = ps2::gs;

namespace {

constexpr u32 kXyoffset1 = 0x18, kScissor1 = 0x40, kAlpha1 = 0x42, kDimx = 0x44, kDthe = 0x45, kColclamp = 0x46,
              kTest1 = 0x47, kFrame1 = 0x4C, kZbuf1 = 0x4E;
constexpr u32 kZbp = 8;  // pages

enum { kPoint, kLine, kLineStrip, kTri, kStrip, kFan, kSprite };

u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; }
u64 xyz(double x, double y, u32 z = 0) { return u64(z) << 32 | u64(y * 16) << 16 | u64(x * 16); }

struct Fixture {
    Fixture() {
        gs::reset();
        w(kFrame1, 0 | u64(1) << 16);                           // block 0, 64 wide, PSMCT32
        w(kZbuf1, kZbp | u64(0) << 24);                         // PSMZ32, writes on
        w(kScissor1, 0 | u64(63) << 16 | u64(0) << 32 | u64(63) << 48);
        w(kXyoffset1, 0);
        w(0x1A, 1);                                             // PRMODECONT: attributes from PRIM
        test(0, 1, 0, 0, 1);                                    // no alpha test, ZTST ALWAYS
        w(kColclamp, 1);
    }
    ~Fixture() { gs::reset(); }
    static void w(u32 reg, u64 v) { gs::gp_write(reg, v); }
    static void test(u32 ate, u32 atst, u32 aref, u32 afail, u32 ztst) {
        w(kTest1, ate | u64(atst) << 1 | u64(aref) << 4 | u64(afail) << 12 | u64(1) << 16 | u64(ztst) << 17);
    }
    static void prim(u32 type, bool iip = false, bool abe = false) {
        w(gs::kRegPrim, type | u32(iip) << 3 | u32(abe) << 6);
    }
    static void color(u64 c) { w(gs::kRegRgbaq, c); }
    static void v(double x, double y, u32 z = 0) { w(gs::kRegXyz2, xyz(x, y, z)); }
    static void sprite(double x0, double y0, double x1, double y1, u32 z = 0) {
        prim(kSprite);
        v(x0, y0);
        v(x1, y1, z);
    }
    /// ALPHA = Cs + Cd (each unscaled): A = Cs, B = 0, C = FIX 0x80, D = Cd.
    static void additive() { w(kAlpha1, 0 | u64(2) << 2 | u64(2) << 4 | u64(1) << 6 | u64(0x80) << 32); }
    static u32 px(u32 x, u32 y) { return gs::read_pixel(gs::PSMCT32, 0, 1, x, y); }
    static u32 zpx(u32 x, u32 y) { return gs::read_pixel(gs::PSMZ32, kZbp * 32, 1, x, y); }
};

int count(u32 value) {
    int n = 0;
    for (u32 y = 0; y < 64; ++y)
        for (u32 x = 0; x < 64; ++x) n += Fixture::px(x, y) == value;
    return n;
}

}  // namespace

TEST_CASE("raster: sprite covers pixels whose centre is inside [x0, x1) x [y0, y1)") {
    Fixture f;
    f.color(rgba(1, 2, 3, 4));
    f.sprite(2, 3, 6, 5);
    CHECK(count(rgba(1, 2, 3, 4)) == 4 * 2);
    CHECK(f.px(2, 3) == rgba(1, 2, 3, 4));
    CHECK(f.px(5, 4) == rgba(1, 2, 3, 4));
    CHECK(f.px(6, 4) == 0);
    CHECK(f.px(5, 5) == 0);
    f.sprite(10.25, 10, 12.75, 11);  // centres 10.5, 11.5 are inside, 12.5 is inside, 13.5 is not
    CHECK(f.px(10, 10) == rgba(1, 2, 3, 4));
    CHECK(f.px(12, 10) == rgba(1, 2, 3, 4));
    CHECK(f.px(13, 10) == 0);
}

TEST_CASE("raster: triangles sharing an edge cover every pixel exactly once (top-left rule)") {
    // Quad (0,0)-(8,8) split along its diagonal; both orientations of the second triangle.
    for (int flip = 0; flip < 2; ++flip) {
        Fixture g;
        g.additive();
        g.color(rgba(0x10, 0x10, 0x10, 0x80));
        g.prim(kTri, false, true);
        g.v(0, 0); g.v(8, 0); g.v(0, 8);
        if (flip) { g.v(0, 8); g.v(8, 8); g.v(8, 0); } else { g.v(8, 0); g.v(8, 8); g.v(0, 8); }
        for (u32 y = 0; y < 10; ++y)
            for (u32 x = 0; x < 10; ++x) {
                CAPTURE(flip); CAPTURE(x); CAPTURE(y);
                CHECK((g.px(x, y) & 0xFF) == (x < 8 && y < 8 ? 0x10u : 0u));
            }
    }
}

TEST_CASE("raster: triangle edges on pixel centres follow top-left") {
    Fixture f;
    f.color(rgba(9, 9, 9, 9));
    f.prim(kTri);
    // Right triangle with its legs on centre lines x = 0.5 .. 8.5: pixel column 0 sits on the left
    // (vertical) edge and is in; row 0 sits on the top edge and is in; the hypotenuse is not.
    f.v(0.5, 0.5); f.v(8.5, 0.5); f.v(0.5, 8.5);
    CHECK(f.px(0, 0) == rgba(9, 9, 9, 9));
    CHECK(f.px(7, 0) == rgba(9, 9, 9, 9));
    CHECK(f.px(8, 0) == 0);   // the right end of the top edge is on the hypotenuse (bottom-right)
    CHECK(f.px(0, 7) == rgba(9, 9, 9, 9));
    CHECK(f.px(0, 8) == 0);   // the bottom vertex
    CHECK(f.px(4, 4) == 0);   // on the hypotenuse: not top, not left
}

TEST_CASE("raster: scissor clips inclusively") {
    Fixture f;
    f.w(kScissor1, 4 | u64(9) << 16 | u64(2) << 32 | u64(6) << 48);
    f.color(rgba(7, 7, 7, 7));
    f.sprite(0, 0, 20, 20);
    CHECK(count(rgba(7, 7, 7, 7)) == 6 * 5);
    CHECK(f.px(4, 2) == rgba(7, 7, 7, 7));
    CHECK(f.px(9, 6) == rgba(7, 7, 7, 7));
    CHECK(f.px(3, 2) == 0);
    CHECK(f.px(10, 6) == 0);
    CHECK(f.px(9, 7) == 0);
}

TEST_CASE("raster: flat triangle takes the last vertex colour, gouraud interpolates") {
    Fixture f;
    f.prim(kTri, false);
    f.color(rgba(0, 0, 0, 0)); f.v(0, 0);
    f.color(rgba(240, 0, 0, 0)); f.v(32, 0);
    f.color(rgba(0, 0, 100, 0)); f.v(0, 32);
    CHECK(f.px(3, 3) == rgba(0, 0, 100, 0));
    gs::reset();
    Fixture g;
    g.prim(kTri, true);
    g.color(rgba(0, 0, 0, 0)); g.v(0, 0);
    g.color(rgba(240, 0, 0, 0)); g.v(32, 0);
    g.color(rgba(0, 0, 100, 0)); g.v(0, 32);
    // Pixel (15, 0): centre (15.5, 0.5): weights v1 = 15.5/32, v2 = 0.5/32.
    const u32 p = g.px(15, 0);
    CHECK(int(p & 0xFF) == 116);       // 240 * 15.5 / 32 = 116.25
    CHECK(int((p >> 16) & 0xFF) == 2); // 100 * 0.5 / 32 = 1.56, rounded
    CHECK(((p >> 8) & 0xFF) == 0);
}

TEST_CASE("raster: ZTST, Z buffer writes and ZMSK") {
    struct Row { u32 ztst; u32 z2; bool passes; };
    const Row rows[] = {{0, 200, false}, {1, 10, true},  {2, 99, false}, {2, 100, true}, {2, 101, true},
                        {3, 100, false}, {3, 101, true}, {3, 99, false}};
    for (const Row& r : rows) {
        CAPTURE(r.ztst); CAPTURE(r.z2);
        Fixture f;
        f.color(rgba(1, 1, 1, 1));
        f.sprite(0, 0, 4, 4, 100);
        f.test(0, 1, 0, 0, r.ztst);
        f.color(rgba(2, 2, 2, 2));
        f.sprite(0, 0, 4, 4, r.z2);
        CHECK(f.px(1, 1) == (r.passes ? rgba(2, 2, 2, 2) : rgba(1, 1, 1, 1)));
        CHECK(f.zpx(1, 1) == (r.passes ? r.z2 : 100u));
    }
    Fixture f;  // ZMSK: colour drawn, Z kept
    f.w(kZbuf1, kZbp | u64(1) << 32);
    f.color(rgba(5, 5, 5, 5));
    f.sprite(0, 0, 2, 2, 77);
    CHECK(f.px(0, 0) == rgba(5, 5, 5, 5));
    CHECK(f.zpx(0, 0) == 0);
}

TEST_CASE("raster: Z24 and Z16 buffers keep their own width") {
    Fixture f;
    f.w(kZbuf1, kZbp | u64(1) << 24);  // PSMZ24
    f.color(rgba(1, 1, 1, 1));
    f.sprite(0, 0, 2, 2, 0x01234567);
    CHECK(gs::read_pixel(gs::PSMZ24, kZbp * 32, 1, 0, 0) == 0x234567u);
    f.w(kZbuf1, kZbp | u64(2) << 24);  // PSMZ16
    f.sprite(8, 0, 10, 2, 0x01234567);
    CHECK(gs::read_pixel(gs::PSMZ16, kZbp * 32, 1, 8, 0) == 0x4567u);
}

TEST_CASE("raster: FBMSK keeps the masked bits") {
    Fixture f;
    f.color(rgba(0x11, 0x22, 0x33, 0x44));
    f.sprite(0, 0, 2, 2);
    f.w(kFrame1, 0 | u64(1) << 16 | u64(0xFF00FF00u) << 32);  // protect G and A
    f.color(rgba(0xAA, 0xBB, 0xCC, 0xDD));
    f.sprite(0, 0, 2, 2);
    CHECK(f.px(1, 1) == rgba(0xAA, 0x22, 0xCC, 0x44));
}

TEST_CASE("raster: blend equation and COLCLAMP") {
    Fixture f;
    f.color(rgba(100, 100, 100, 0x80));
    f.sprite(0, 0, 8, 8);
    // (Cs - Cd) * As >> 7 + Cd, As = 0x40: R (200-100)*64>>7 = 50 -> 150; G unchanged; B (50-100)*64>>7 = -25 -> 75.
    f.w(kAlpha1, 0 | u64(1) << 2 | u64(0) << 4 | u64(1) << 6);
    f.color(rgba(200, 100, 50, 0x40));
    f.prim(kSprite, false, true);
    f.v(0, 0); f.v(2, 2);
    CHECK(f.px(0, 0) == rgba(150, 100, 75, 0x40));
    CHECK(f.px(4, 4) == rgba(100, 100, 100, 0x80));
    // Cs + Cd = 300: clamped to 255, or wrapped to 44.
    f.additive();
    f.color(rgba(200, 0, 0, 0x80));
    f.prim(kSprite, false, true);
    f.v(4, 4); f.v(6, 6);
    CHECK((f.px(4, 4) & 0xFF) == 255u);
    f.w(kColclamp, 0);
    f.v(4, 4); f.v(6, 6);
    CHECK((f.px(4, 4) & 0xFF) == u32((255 + 200) & 0xFF));
    // Destination alpha as C (ALPHA C = 1): Ad = 0x80 -> full weight.
    f.w(kColclamp, 1);
    f.w(kAlpha1, 0 | u64(1) << 2 | u64(1) << 4 | u64(1) << 6);
    f.color(rgba(0, 0, 0, 0));
    f.v(4, 4); f.v(6, 6);
    CHECK((f.px(4, 4) & 0xFF) == 0u);  // Cd = 199, Ad = 0x80: (0 - 199) * 0x80 >> 7 + 199 = 0
}

TEST_CASE("raster: PABE skips blending for pixels with alpha MSB clear") {
    Fixture f;
    f.color(rgba(100, 100, 100, 0x80));
    f.sprite(0, 0, 4, 4);
    f.w(kAlpha1, 0 | u64(1) << 2 | u64(0) << 4 | u64(1) << 6);
    f.w(0x49, 1);  // PABE
    f.prim(kSprite, false, true);
    f.color(rgba(200, 200, 200, 0x7F));
    f.v(0, 0); f.v(2, 2);
    CHECK(f.px(0, 0) == rgba(200, 200, 200, 0x7F));
}

TEST_CASE("raster: alpha test fail modes") {
    struct Row { u32 afail; u32 colour; u32 z; };
    const u32 old = rgba(1, 2, 3, 4);
    // ATST NEVER (0): KEEP, FB_ONLY, ZB_ONLY, RGB_ONLY.
    const Row rows[] = {{0, old, 0}, {1, rgba(9, 8, 7, 6), 0}, {2, old, 50}, {3, rgba(9, 8, 7, 4), 0}};
    for (const Row& r : rows) {
        CAPTURE(r.afail);
        Fixture f;
        f.color(old);
        f.sprite(0, 0, 2, 2);
        f.test(1, 0, 0, r.afail, 1);
        f.color(rgba(9, 8, 7, 6));
        f.sprite(0, 0, 2, 2, 50);
        CHECK(f.px(0, 0) == r.colour);
        CHECK(f.zpx(0, 0) == r.z);
    }
    Fixture f;  // ATST GREATER (6) than AREF 0x40
    f.test(1, 6, 0x40, 0, 1);
    f.color(rgba(1, 1, 1, 0x40));
    f.sprite(0, 0, 1, 1);
    f.color(rgba(2, 2, 2, 0x41));
    f.sprite(1, 0, 2, 1);
    CHECK(f.px(0, 0) == 0);
    CHECK(f.px(1, 0) == rgba(2, 2, 2, 0x41));
}

TEST_CASE("raster: dither matrix on a 16-bit frame") {
    Fixture f;
    f.w(kFrame1, 0 | u64(1) << 16 | u64(gs::PSMCT16) << 24);
    f.w(kDthe, 1);
    f.w(kDimx, 3 | u64(4) << 4);  // entry (0,0) = +3, entry (1,0) = -4
    f.color(rgba(0x87, 0x87, 0x87, 0x80));
    f.sprite(0, 0, 3, 1);
    const auto r5 = [](u32 x) { return gs::read_pixel(gs::PSMCT16, 0, 1, x, 0) & 0x1F; };
    CHECK(r5(0) == 17u);  // 0x8A >> 3
    CHECK(r5(1) == 16u);  // 0x83 >> 3
    CHECK(r5(2) == 16u);  // entry (2,0) = 0: 0x87 >> 3
    CHECK((gs::read_pixel(gs::PSMCT16, 0, 1, 0, 0) >> 15) == 1u);
}

TEST_CASE("raster: strip, fan and XYZ3 assembly") {
    Fixture f;
    f.additive();
    f.color(rgba(0x10, 0, 0, 0x80));
    f.prim(kStrip, false, true);
    f.v(0, 0); f.v(8, 0); f.v(0, 8); f.v(8, 8);
    for (u32 y = 0; y < 10; ++y)
        for (u32 x = 0; x < 10; ++x) CHECK((f.px(x, y) & 0xFF) == (x < 8 && y < 8 ? 0x10u : 0u));

    Fixture g;
    g.additive();
    g.color(rgba(0x10, 0, 0, 0x80));
    g.prim(kFan, false, true);
    g.v(0, 0); g.v(8, 0); g.v(8, 8); g.v(0, 8);
    for (u32 y = 0; y < 10; ++y)
        for (u32 x = 0; x < 10; ++x) CHECK((g.px(x, y) & 0xFF) == (x < 8 && y < 8 ? 0x10u : 0u));

    Fixture h;  // XYZ3 queues without drawing; the next XYZ2 completes the sprite
    h.color(rgba(3, 3, 3, 3));
    h.prim(kSprite);
    h.w(gs::kRegXyz3, xyz(0, 0));
    CHECK(h.px(0, 0) == 0);
    h.v(2, 2);
    CHECK(h.px(1, 1) == rgba(3, 3, 3, 3));
    // A PRIM write drops a half-assembled primitive.
    h.prim(kSprite);
    h.v(10, 10);
    h.prim(kSprite);
    h.v(14, 14);
    CHECK(h.px(12, 12) == 0);
}

TEST_CASE("raster: XYOFFSET is subtracted") {
    Fixture f;
    f.w(kXyoffset1, u64(2048 * 16) | u64(2048 * 16) << 32);
    f.color(rgba(6, 6, 6, 6));
    f.sprite(2048 + 2, 2048 + 3, 2048 + 4, 2048 + 4);
    CHECK(count(rgba(6, 6, 6, 6)) == 2);
    CHECK(f.px(2, 3) == rgba(6, 6, 6, 6));
    CHECK(f.px(3, 3) == rgba(6, 6, 6, 6));
}

TEST_CASE("raster: points and lines") {
    Fixture f;
    f.color(rgba(8, 8, 8, 8));
    f.prim(kPoint);
    f.v(5.5, 6.25);
    CHECK(count(rgba(8, 8, 8, 8)) == 1);
    CHECK(f.px(5, 6) == rgba(8, 8, 8, 8));
    f.prim(kLine);
    f.v(10, 20); f.v(16, 20);  // columns whose centre is in [10, 16)
    CHECK(count(rgba(8, 8, 8, 8)) == 1 + 6);
    CHECK(f.px(10, 20) == rgba(8, 8, 8, 8));
    CHECK(f.px(15, 20) == rgba(8, 8, 8, 8));
    f.prim(kLineStrip);
    f.v(30, 30); f.v(30, 34); f.v(34, 34);  // two legs of 4 pixels
    CHECK(f.px(30, 32) == rgba(8, 8, 8, 8));
    CHECK(f.px(33, 34) == rgba(8, 8, 8, 8));
}
