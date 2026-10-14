// M3.5b: texturing in the rasterizer (ps2/gs/texture.h), driven through gs::gp_write like a GIF
// packet. A 64x64 PSMCT32 frame at block 0, textures at block 64 and CLUTs at block 128 (both
// written with gs::write_pixel); sprites with FST=1 UV map 1:1 onto pixels unless a test says
// otherwise. Expected values are worked out by hand from ps2tek's TFX / TEXA / CLAMP / CLD tables.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

using namespace recomp;
namespace gs = ps2::gs;

namespace {

constexpr u32 kSt = 0x02, kUv = 0x03, kTex0 = 0x06, kClamp1 = 0x08, kTex1 = 0x14, kTexclut = 0x1C, kScissor1 = 0x40,
              kTest1 = 0x47, kFrame1 = 0x4C, kZbuf1 = 0x4E, kTexa = 0x3B, kColclamp = 0x46;
constexpr u32 kTbp = 64, kCbp = 128;
enum { kTri = 3, kSprite = 6 };
enum { kModulate, kDecal, kHighlight, kHighlight2 };

u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; }
u64 fbits(float f) {
    u32 b;
    std::memcpy(&b, &f, 4);
    return b;
}

struct T0 {
    u32 tbp = kTbp, tbw = 1, psm = gs::PSMCT32, tw = 2, th = 2, tcc = 1, tfx = kDecal;
    u32 cbp = kCbp, cpsm = gs::PSMCT32, csm = 0, csa = 0, cld = 1;
    u64 pack() const {
        return u64(tbp) | u64(tbw) << 14 | u64(psm) << 20 | u64(tw) << 26 | u64(th) << 30 | u64(tcc) << 34 |
               u64(tfx) << 35 | u64(cbp) << 37 | u64(cpsm) << 51 | u64(csm) << 55 | u64(csa) << 56 | u64(cld) << 61;
    }
};

struct Fixture {
    Fixture() {
        gs::reset();
        w(kFrame1, u64(1) << 16);  // block 0, 64 wide, PSMCT32
        w(kZbuf1, 8 | u64(1) << 32);  // Z writes masked
        w(kScissor1, u64(63) << 16 | u64(63) << 48);
        w(0x18, 0);
        w(0x1A, 1);  // PRMODECONT: attributes from PRIM
        w(kTest1, u64(1) << 1 | u64(1) << 16 | u64(1) << 17);  // no alpha test, ZTST ALWAYS
        w(kColclamp, 1);
        w(gs::kRegRgbaq, rgba(0x80, 0x80, 0x80, 0x80));
    }
    ~Fixture() { gs::reset(); }
    static void w(u32 reg, u64 v) { gs::gp_write(reg, v); }
    static void tex0(const T0& t) { w(kTex0, t.pack()); }
    static void clamp(u32 wms, u32 wmt, u32 minu = 0, u32 maxu = 0) {
        w(kClamp1, u64(wms) | u64(wmt) << 2 | u64(minu) << 4 | u64(maxu) << 14);
    }
    static void filter(u32 mag, u32 min) { w(kTex1, u64(mag) << 5 | u64(min) << 6); }
    static void texa(u32 a0, u32 aem, u32 a1) { w(kTexa, u64(a0) | u64(aem) << 15 | u64(a1) << 32); }
    static void texel(u32 psm, u32 x, u32 y, u32 v, u32 bw = 1) { gs::write_pixel(psm, kTbp, bw, x, y, v); }
    /// Textured sprite, FST=1: pixels (x0,y0)-(x1,y1) show texels (u0,v0)-(u1,v1).
    static void sprite(double x0, double y0, double x1, double y1, double u0, double v0, double u1, double v1) {
        w(gs::kRegPrim, kSprite | 1u << 4 | 1u << 8);
        w(kUv, u64(u0 * 16) | u64(v0 * 16) << 16);
        w(gs::kRegXyz2, u64(y0 * 16) << 16 | u64(x0 * 16));
        w(kUv, u64(u1 * 16) | u64(v1 * 16) << 16);
        w(gs::kRegXyz2, u64(y1 * 16) << 16 | u64(x1 * 16));
    }
    static u32 px(u32 x, u32 y) { return gs::read_pixel(gs::PSMCT32, 0, 1, x, y); }
};

u32 tx(u32 x, u32 y) { return rgba(x * 10, y * 10 + 1, 5, 0x40); }

void fill_ct32() {
    for (u32 y = 0; y < 4; ++y)
        for (u32 x = 0; x < 4; ++x) Fixture::texel(gs::PSMCT32, x, y, tx(x, y));
}

}  // namespace

TEST_CASE("texture: CT32 decal, one texel per pixel") {
    Fixture f;
    fill_ct32();
    f.tex0(T0{});
    f.sprite(8, 8, 12, 12, 0, 0, 4, 4);
    for (u32 y = 0; y < 4; ++y)
        for (u32 x = 0; x < 4; ++x) CHECK(f.px(8 + x, 8 + y) == tx(x, y));
    CHECK(f.px(12, 8) == 0);
}

TEST_CASE("texture: CT24 takes alpha from TA0, AEM makes black transparent") {
    Fixture f;
    f.texel(gs::PSMCT24, 0, 0, 0x336699);
    f.texel(gs::PSMCT24, 1, 0, 0x000000);
    f.tex0(T0{.psm = gs::PSMCT24, .tw = 1, .th = 0});
    f.texa(0x30, 0, 0x70);
    f.sprite(0, 0, 2, 1, 0, 0, 2, 1);
    CHECK(f.px(0, 0) == rgba(0x99, 0x66, 0x33, 0x30));
    CHECK(f.px(1, 0) == rgba(0, 0, 0, 0x30));
    f.texa(0x30, 1, 0x70);
    f.sprite(0, 2, 2, 3, 0, 0, 2, 1);
    CHECK(f.px(0, 2) == rgba(0x99, 0x66, 0x33, 0x30));
    CHECK(f.px(1, 2) == rgba(0, 0, 0, 0));
}

TEST_CASE("texture: CT16 and CT16S expand RGB5551 with TA0/TA1") {
    for (u32 psm : {gs::PSMCT16, gs::PSMCT16S}) {
        Fixture f;
        f.texel(psm, 0, 0, 0x8000u | 3u << 10 | 2u << 5 | 1u);  // A=1: TA1
        f.texel(psm, 1, 0, 3u << 10 | 2u << 5 | 1u);            // A=0: TA0
        f.texel(psm, 2, 0, 0);                                  // black, A=0
        f.tex0(T0{.psm = psm, .tw = 2, .th = 0});
        f.texa(0x20, 0, 0x60);
        f.sprite(0, 0, 3, 1, 0, 0, 3, 1);
        CHECK(f.px(0, 0) == rgba(8, 16, 24, 0x60));
        CHECK(f.px(1, 0) == rgba(8, 16, 24, 0x20));
        CHECK(f.px(2, 0) == rgba(0, 0, 0, 0x20));
        f.texa(0x20, 1, 0x60);
        f.sprite(0, 1, 3, 2, 0, 0, 3, 1);
        CHECK(f.px(2, 1) == rgba(0, 0, 0, 0));
        CHECK(f.px(1, 1) == rgba(8, 16, 24, 0x20));
    }
}

TEST_CASE("texture: T8 with a CT32 CSM1 CLUT (index bits 3 and 4 swapped in the buffer)") {
    Fixture f;
    auto swap = [](u32 i) { return (i & ~0x18u) | ((i & 8u) << 1) | ((i & 0x10u) >> 1); };
    for (u32 e = 0; e < 256; ++e) {
        const u32 p = swap(e);
        gs::write_pixel(gs::PSMCT32, kCbp, 1, p % 16, p / 16, rgba(e, 255 - e, e / 2, 0x80));
    }
    for (u32 y = 0; y < 4; ++y)
        for (u32 x = 0; x < 8; ++x) f.texel(gs::PSMT8, x, y, 4 * (x + 8 * y), 2);  // 0, 4, .. 124: crosses 8 and 16
    f.tex0(T0{.tbw = 2, .psm = gs::PSMT8, .tw = 3, .th = 2});
    f.sprite(0, 0, 8, 4, 0, 0, 8, 4);
    for (u32 y = 0; y < 4; ++y)
        for (u32 x = 0; x < 8; ++x) {
            const u32 e = 4 * (x + 8 * y);
            CHECK(f.px(x, y) == rgba(e, 255 - e, e / 2, 0x80));
        }
}

TEST_CASE("texture: T4 with CT32 and CT16 CLUTs at a CSA") {
    Fixture f;
    for (u32 e = 0; e < 16; ++e) {
        gs::write_pixel(gs::PSMCT32, kCbp, 1, e % 8, e / 8, rgba(e * 16, 7, 9, 0x70));
        gs::write_pixel(gs::PSMCT16, kCbp + 4, 1, e % 8, e / 8, 0x8000u | e << 10 | 2u << 5 | 1u);
    }
    for (u32 x = 0; x < 16; ++x) f.texel(gs::PSMT4, x, 0, x, 2);
    f.tex0(T0{.tbw = 2, .psm = gs::PSMT4, .tw = 4, .th = 0, .csa = 3});
    f.sprite(0, 0, 16, 1, 0, 0, 16, 1);
    for (u32 x = 0; x < 16; ++x) CHECK(f.px(x, 0) == rgba(x * 16, 7, 9, 0x70));
    f.texa(0, 0, 0x55);
    f.tex0(T0{.tbw = 2, .psm = gs::PSMT4, .tw = 4, .th = 0, .cbp = kCbp + 4, .cpsm = gs::PSMCT16, .csa = 31});
    f.sprite(0, 1, 16, 2, 0, 0, 16, 1);
    for (u32 x = 0; x < 16; ++x) CHECK(f.px(x, 1) == rgba(8, 16, x * 8, 0x55));
}

TEST_CASE("texture: T8 with a CT16 CSM2 CLUT read from a line at TEXCLUT") {
    Fixture f;
    for (u32 e = 0; e < 256; ++e) gs::write_pixel(gs::PSMCT16, kCbp, 1, 16 + e, 3, e < 128 ? e : 0x8000u | e);
    f.w(kTexclut, u64(1) | u64(1) << 6 | u64(3) << 12);  // CBW 1, COU 1 (x = 16), COV 3
    for (u32 x = 0; x < 4; ++x) f.texel(gs::PSMT8, x, 0, x * 60, 2);
    f.texa(0x10, 0, 0x50);
    f.tex0(T0{.tbw = 2, .psm = gs::PSMT8, .tw = 2, .th = 0, .cpsm = gs::PSMCT16, .csm = 1});
    f.sprite(0, 0, 4, 1, 0, 0, 4, 1);
    CHECK(f.px(0, 0) == rgba(0, 0, 0, 0x10));
    CHECK(f.px(1, 0) == rgba(60 % 32 * 8, (60 >> 5 & 31) * 8, 0, 0x10));
    CHECK(f.px(3, 0) == rgba(180 % 32 * 8, (180 >> 5 & 31) * 8, 0, 0x50));  // 180 >= 128: A=1
}

TEST_CASE("texture: CLD controls when the CLUT buffer reloads") {
    Fixture f;
    f.texel(gs::PSMT8, 0, 0, 5, 2);
    auto clut = [&](u32 cbp, u32 v) { gs::write_pixel(gs::PSMCT32, cbp, 1, 5, 0, v); };
    auto draw = [&](T0 t) {
        t.tbw = 2, t.psm = gs::PSMT8, t.tw = 0, t.th = 0;
        f.tex0(t);
        f.sprite(0, 0, 1, 1, 0, 0, 1, 1);
        return f.px(0, 0);
    };
    clut(kCbp, 0x11);
    CHECK(draw(T0{.cld = 1}) == 0x11);
    clut(kCbp, 0x22);
    CHECK(draw(T0{.cld = 0}) == 0x11);                  // no load
    CHECK(draw(T0{.cld = 1}) == 0x22);                  // load
    clut(kCbp, 0x33);
    CHECK(draw(T0{.cld = 2}) == 0x33);                  // load, CBP0 = kCbp
    clut(kCbp, 0x44);
    CHECK(draw(T0{.cld = 4}) == 0x33);                  // CBP == CBP0: no load
    clut(kCbp + 8, 0x55);
    CHECK(draw(T0{.cbp = kCbp + 8, .cld = 4}) == 0x55);  // CBP != CBP0: load, CBP0 = kCbp + 8
    clut(kCbp + 8, 0x66);
    CHECK(draw(T0{.cbp = kCbp + 8, .cld = 5}) == 0x66);  // CBP1 is still 0: load
    clut(kCbp + 8, 0x77);
    CHECK(draw(T0{.cbp = kCbp + 8, .cld = 5}) == 0x66);  // CBP == CBP1 now: no load
    CHECK(draw(T0{.cbp = kCbp + 8, .cld = 3}) == 0x77);  // CLD 3 always loads
}

TEST_CASE("texture: TEX2 reloads the CLUT with the TEX0 fields it carries") {
    Fixture f;
    f.texel(gs::PSMT8, 0, 0, 5, 2);
    gs::write_pixel(gs::PSMCT32, kCbp, 1, 5, 0, 0x99);
    f.tex0(T0{.tbw = 2, .psm = gs::PSMT8, .tw = 0, .th = 0, .cld = 0});
    f.sprite(0, 0, 1, 1, 0, 0, 1, 1);
    CHECK(f.px(0, 0) == 0);
    f.w(0x16, u64(gs::PSMT8) << 20 | u64(kCbp) << 37 | u64(1) << 61);
    f.sprite(0, 1, 1, 2, 0, 0, 1, 1);
    CHECK(f.px(0, 1) == 0x99);
}

TEST_CASE("texture: wrap modes") {
    Fixture f;
    fill_ct32();  // 4 wide
    f.tex0(T0{.tw = 2, .th = 0});
    auto row = [&](u32 y, u32 wms, u32 minu, u32 maxu) {
        f.clamp(wms, 0, minu, maxu);
        f.sprite(0, y, 8, y + 1, 0, 0, 8, 1);
    };
    row(0, 0, 0, 0);
    for (u32 x = 0; x < 8; ++x) CHECK(f.px(x, 0) == tx(x & 3, 0));            // REPEAT
    row(1, 1, 0, 0);
    for (u32 x = 0; x < 8; ++x) CHECK(f.px(x, 1) == tx(x < 3 ? x : 3, 0));    // CLAMP
    row(2, 2, 1, 2);
    for (u32 x = 0; x < 8; ++x) CHECK(f.px(x, 2) == tx(x < 1 ? 1 : x > 2 ? 2 : x, 0));  // REGION_CLAMP [1, 2]
    row(3, 3, 1, 2);
    for (u32 x = 0; x < 8; ++x) CHECK(f.px(x, 3) == tx((x & 1) | 2, 0));      // REGION_REPEAT: (u & MINU) | MAXU
}

TEST_CASE("texture: point versus bilinear, MMAG versus MMIN") {
    Fixture f;
    f.texel(gs::PSMCT32, 0, 0, rgba(0, 0, 0, 0x80));
    f.texel(gs::PSMCT32, 1, 0, rgba(200, 200, 200, 0x80));
    f.tex0(T0{.tw = 1, .th = 0});
    f.clamp(1, 1);
    f.filter(0, 0);
    f.sprite(0, 0, 8, 1, 0, 0, 2, 1);  // 4 pixels per texel: magnified
    for (u32 x = 0; x < 8; ++x) CHECK((f.px(x, 0) & 0xFF) == (x < 4 ? 0u : 200u));
    f.filter(1, 0);
    f.sprite(0, 1, 8, 2, 0, 0, 2, 1);
    // taps at u - 0.5 with u = (x + 0.5) / 4: x = 0, 1 clamp both taps to texel 0, x = 2 is 0.125 of the way to texel 1
    const u32 expect[8] = {0, 0, 25, 75, 125, 175, 200, 200};
    for (u32 x = 0; x < 8; ++x) CHECK((f.px(x, 1) & 0xFF) == expect[x]);
    // minification (4 texels per pixel) uses MMIN: nearest here although MMAG is linear
    for (u32 x = 0; x < 4; ++x) f.texel(gs::PSMCT32, x, 0, rgba(40 * x, 0, 0, 0x80));
    f.tex0(T0{.tw = 2, .th = 0});
    f.sprite(0, 2, 1, 3, 0, 0, 4, 1);
    CHECK((f.px(0, 2) & 0xFF) == 80u);  // u = 2.0 -> texel 2 (linear would give 60)
}

TEST_CASE("texture: indexed bilinear uses Play!'s corner convention") {
    Fixture f;
    gs::write_pixel(gs::PSMCT32, kCbp, 1, 0, 0, rgba(0, 0, 0, 0x80));
    gs::write_pixel(gs::PSMCT32, kCbp, 1, 1, 0, rgba(200, 200, 200, 0x80));
    f.texel(gs::PSMT8, 0, 0, 0, 2);
    f.texel(gs::PSMT8, 1, 0, 1, 2);
    f.tex0(T0{.tbw = 2, .psm = gs::PSMT8, .tw = 1, .th = 0});
    f.clamp(1, 1);
    f.filter(1, 1);
    f.sprite(0, 0, 8, 1, 0, 0, 2, 1);
    // taps floor(u), floor(u) + 1 with weight fract(u): u = 0.125, 0.375, ... 1.875
    const u32 expect[8] = {25, 75, 125, 175, 200, 200, 200, 200};
    for (u32 x = 0; x < 8; ++x) CHECK((f.px(x, 0) & 0xFF) == expect[x]);
}

TEST_CASE("texture: TFX and TCC") {
    Fixture f;
    f.texel(gs::PSMCT32, 0, 0, rgba(100, 100, 100, 0x40));
    f.w(gs::kRegRgbaq, rgba(0x80, 0x40, 0x20, 0x30));
    struct Case {
        u32 tfx, tcc;
        u32 expect;
    };
    const Case cases[] = {
        {kModulate, 1, rgba(100, 50, 25, 0x40 * 0x30 >> 7)},
        {kModulate, 0, rgba(100, 50, 25, 0x30)},
        {kDecal, 1, rgba(100, 100, 100, 0x40)},
        {kDecal, 0, rgba(100, 100, 100, 0x30)},
        {kHighlight, 1, rgba(148, 98, 73, 0x70)},
        {kHighlight, 0, rgba(148, 98, 73, 0x30)},
        {kHighlight2, 1, rgba(148, 98, 73, 0x40)},
        {kHighlight2, 0, rgba(148, 98, 73, 0x30)},
    };
    u32 y = 0;
    for (const Case& c : cases) {
        f.tex0(T0{.tw = 0, .th = 0, .tcc = c.tcc, .tfx = c.tfx});
        f.sprite(0, y, 1, y + 1, 0, 0, 1, 1);
        CHECK(f.px(0, y) == c.expect);
        ++y;
    }
    // MODULATE saturates at 255: 200 * 0x80 * 2 / 0x80 would exceed it only above 0x80
    f.w(gs::kRegRgbaq, rgba(0xFF, 0xFF, 0xFF, 0x80));
    f.texel(gs::PSMCT32, 0, 0, rgba(200, 200, 200, 0x80));
    f.tex0(T0{.tw = 0, .th = 0, .tfx = kModulate});
    f.sprite(0, 9, 1, 10, 0, 0, 1, 1);
    CHECK(f.px(0, 9) == rgba(255, 255, 255, 0x80));
}

TEST_CASE("texture: the alpha test sees the textured alpha") {
    Fixture f;
    f.texel(gs::PSMCT32, 0, 0, rgba(10, 20, 30, 0x10));
    f.texel(gs::PSMCT32, 1, 0, rgba(10, 20, 30, 0x70));
    f.tex0(T0{.tw = 1, .th = 0});
    f.w(kTest1, 1u | u64(5) << 1 | u64(0x40) << 4);  // ATE, GEQUAL 0x40, KEEP
    f.sprite(0, 0, 2, 1, 0, 0, 2, 1);
    CHECK(f.px(0, 0) == 0);
    CHECK(f.px(1, 0) == rgba(10, 20, 30, 0x70));
}

TEST_CASE("texture: ST/Q is perspective correct") {
    Fixture f;
    for (u32 x = 0; x < 16; ++x) f.texel(gs::PSMCT32, x, 0, tx(x, 0));
    f.tex0(T0{.tw = 4, .th = 0});
    f.clamp(1, 1);
    f.w(gs::kRegPrim, kTri | 1u << 4);  // TME, FST = 0
    auto vtx = [&](double x, double y, float s, float q) {
        f.w(kSt, fbits(s) | fbits(0.0f) << 32);
        f.w(gs::kRegRgbaq, rgba(0x80, 0x80, 0x80, 0x80) | fbits(q) << 32);
        f.w(gs::kRegXyz2, u64(y * 16) << 16 | u64(x * 16));
    };
    vtx(0, 0, 0.0f, 1.0f);
    vtx(16, 0, 4.0f, 4.0f);  // s/q = 1 at the right vertex
    vtx(0, 16, 0.0f, 1.0f);
    // pixel (7, 0): weights .5 / .46875 / .03125 -> s = 1.875, q = 2.40625, u = 16 * s / q = 12.47
    CHECK(f.px(7, 0) == tx(12, 0));
    CHECK(f.px(0, 0) == tx(1, 0));  // s = 0.125, q = 1.09375 -> u = 1.83
}

TEST_CASE("texture: ST on a sprite maps linearly between its two vertices") {
    Fixture f;
    for (u32 x = 0; x < 4; ++x) f.texel(gs::PSMCT32, x, 0, tx(x, 0));
    f.tex0(T0{.tw = 2, .th = 0});
    f.w(gs::kRegPrim, kSprite | 1u << 4);
    f.w(kSt, fbits(0.0f) | fbits(0.0f) << 32);
    f.w(gs::kRegRgbaq, rgba(0x80, 0x80, 0x80, 0x80) | fbits(1.0f) << 32);
    f.w(gs::kRegXyz2, 0);
    f.w(kSt, fbits(1.0f) | fbits(1.0f) << 32);
    f.w(gs::kRegXyz2, u64(16) << 16 | u64(4 * 16));
    for (u32 x = 0; x < 4; ++x) CHECK(f.px(x, 0) == tx(x, 0));
}
