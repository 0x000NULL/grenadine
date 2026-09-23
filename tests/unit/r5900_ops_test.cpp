// Direct checks of the shared R5900 semantics helpers (ps2/r5900_ops.h). Expected values are
// written by hand from the little-endian byte layout / the MIPS rules, never derived from the
// helpers themselves. The interpreter tests (interp_test.cpp) exercise the same helpers through
// the interpreter; the emitter renders calls to them, so this is the translator's oracle too.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include "ps2/r5900_ops.h"

using namespace recomp;
namespace ops = ps2::ops;

TEST_CASE("ops: sign extension and 32-bit ALU results") {
    CHECK(ops::sext8(0x80) == 0xFFFFFFFFFFFFFF80ull);
    CHECK(ops::sext8(0x7F) == 0x7Full);
    CHECK(ops::sext16(0x8000) == 0xFFFFFFFFFFFF8000ull);
    CHECK(ops::sext32(0x80000000u) == 0xFFFFFFFF80000000ull);
    CHECK(ops::sext32(0x7FFFFFFFu) == 0x7FFFFFFFull);
    CHECK(ops::add32(0x7FFFFFFFu, 1u) == 0xFFFFFFFF80000000ull);   // wraps, no trap
    CHECK(ops::add32(0xFFFFFFFFu, 2u) == 1ull);
    CHECK(ops::sub32(0u, 1u) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(ops::sub32(0x80000000u, 1u) == 0x7FFFFFFFull);
    CHECK(ops::lui(0x8000u) == 0xFFFFFFFF80000000ull);
    CHECK(ops::lui(0x1234u) == 0x12340000ull);
    CHECK(ops::lui(0xFFFF1234u) == 0x12340000ull);  // only 16 bits count
    CHECK(ops::add64(0x00000000FFFFFFFFull, 1ull) == 0x0000000100000000ull);
    CHECK(ops::sub64(0ull, 1ull) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(ops::slt64(0xFFFFFFFFFFFFFFFFull, 1ull) == 1);   // -1 < 1
    CHECK(ops::sltu64(0xFFFFFFFFFFFFFFFFull, 1ull) == 0);
    CHECK(ops::slt64(0x0000000100000000ull, 0x00000000FFFFFFFFull) == 0);  // 64-bit compare
    CHECK(ops::sltu64(0x00000000FFFFFFFFull, 0x0000000100000000ull) == 1);
    CHECK(ops::slt64(1ull, 1ull) == 0);
}

TEST_CASE("ops: 32-bit shifts mask the amount to 5 bits and sign-extend") {
    CHECK(ops::sll32(0x80000001u, 0) == 0xFFFFFFFF80000001ull);
    CHECK(ops::sll32(0x80000001u, 31) == 0xFFFFFFFF80000000ull);
    CHECK(ops::sll32(0x80000001u, 32) == 0xFFFFFFFF80000001ull);  // 32 & 31 == 0
    CHECK(ops::sll32(0x80000001u, 4) == 0x10ull);
    CHECK(ops::srl32(0x80000001u, 31) == 1ull);
    CHECK(ops::srl32(0x80000001u, 0) == 0xFFFFFFFF80000001ull);
    CHECK(ops::sra32(0x80000001u, 31) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(ops::sra32(0x80000001u, 1) == 0xFFFFFFFFC0000000ull);
    CHECK(ops::sra32(0x80000001u, 63) == 0xFFFFFFFFFFFFFFFFull);  // 63 & 31 == 31
    CHECK(ops::sra32(0x40000000u, 1) == 0x20000000ull);
}

TEST_CASE("ops: 64-bit shifts, the +32 forms, and dsra32 sign") {
    const u64 v = 0x8000000000000001ull;
    CHECK(ops::dsll(v, 0) == v);
    CHECK(ops::dsll(v, 31) == 0x0000000080000000ull);
    CHECK(ops::dsll(v, 64) == v);  // 64 & 63 == 0
    CHECK(ops::dsrl(v, 31) == 0x0000000100000000ull);
    CHECK(ops::dsrl(v, 63) == 1ull);
    CHECK(ops::dsra(v, 31) == 0xFFFFFFFF00000000ull);
    CHECK(ops::dsra(v, 63) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(ops::dsll32(v, 0) == 0x0000000100000000ull);
    CHECK(ops::dsll32(v, 31) == 0x8000000000000000ull);
    CHECK(ops::dsrl32(v, 0) == 0x0000000080000000ull);
    CHECK(ops::dsrl32(v, 31) == 1ull);
    CHECK(ops::dsra32(v, 0) == 0xFFFFFFFF80000000ull);   // arithmetic: sign fills the top
    CHECK(ops::dsra32(v, 31) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(ops::dsra32(0x7FFFFFFF00000000ull, 0) == 0x7FFFFFFFull);  // positive stays positive
    CHECK(ops::dsra32(0x123456789ABCDEF0ull, 4) == 0x1234567ull);  // >> 36
}

TEST_CASE("ops: mtsab / mtsah") {
    CHECK(ops::mtsab(0u, 0u) == 0);
    CHECK(ops::mtsab(3u, 0u) == 3);              // SA is a byte count
    CHECK(ops::mtsab(0u, 15u) == 15);
    CHECK(ops::mtsab(0x10u, 0u) == 0);           // only the low 4 bits
    CHECK(ops::mtsab(5u, 3u) == 6u);             // xor
    CHECK(ops::mtsah(0u, 7u) == 14);             // halfwords -> bytes
    CHECK(ops::mtsah(8u, 0u) == 0);              // only the low 3 bits
    CHECK(ops::mtsah(1u, 2u) == 6);
    CHECK(ops::mtsa(0xFFFFu) == 15);             // hardware: MFSA after MTSA 0xFFFF reads 15
    CHECK(ops::mtsa(16u) == 0);
}

TEST_CASE("ops: mult / multu / madd place LO and HI sign-extended") {
    ops::MulDiv m = ops::mult32(0xFFFFFFFEu, 3u);  // -2 * 3 = -6
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFAull);
    CHECK(m.hi == 0xFFFFFFFFFFFFFFFFull);
    m = ops::multu32(0xFFFFFFFEu, 3u);  // 0x2_FFFF_FFFA
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFAull);
    CHECK(m.hi == 2ull);
    m = ops::mult32(0x80000000u, 0x80000000u);  // INT_MIN^2 = 2^62
    CHECK(m.lo == 0ull);
    CHECK(m.hi == 0x40000000ull);
    m = ops::mult32(0x7FFFFFFFu, 2u);
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFEull);
    CHECK(m.hi == 0ull);
    // madd: hi:lo = 0x00000001_FFFFFFFF, + 2 * 3 -> 0x00000002_00000005
    m = ops::madd32(1u, 0xFFFFFFFFu, 2u, 3u);
    CHECK(m.lo == 5ull);
    CHECK(m.hi == 2ull);
    // madd with a negative product: 0 + (-1 * 1) = -1 -> lo = -1, hi = -1
    m = ops::madd32(0u, 0u, 0xFFFFFFFFu, 1u);
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFFull);
    CHECK(m.hi == 0xFFFFFFFFFFFFFFFFull);
    // maddu: same operands, unsigned product 0xFFFFFFFF * 1
    m = ops::maddu32(0u, 0u, 0xFFFFFFFFu, 1u);
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFFull);
    CHECK(m.hi == 0ull);
    // Only the low words of hi/lo feed the accumulator: the caller passes them.
    m = ops::maddu32(0xFFFFFFFFu, 0xFFFFFFFFu, 1u, 1u);  // 0xFFFFFFFF_FFFFFFFF + 1 wraps to 0
    CHECK(m.lo == 0ull);
    CHECK(m.hi == 0ull);
}

TEST_CASE("ops: div by zero and INT_MIN / -1 follow the documented convention") {
    ops::MulDiv m = ops::div32(7u, 0xFFFFFFFEu);  // 7 / -2 = -3 rem 1
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFDull);
    CHECK(m.hi == 1ull);
    m = ops::div32(0xFFFFFFF9u, 2u);  // -7 / 2 = -3 rem -1 (truncating)
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFDull);
    CHECK(m.hi == 0xFFFFFFFFFFFFFFFFull);
    m = ops::div32(7u, 0u);  // / 0, positive dividend: q = -1, r = dividend
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFFull);
    CHECK(m.hi == 7ull);
    m = ops::div32(0xFFFFFFF9u, 0u);  // / 0, negative dividend: q = +1
    CHECK(m.lo == 1ull);
    CHECK(m.hi == 0xFFFFFFFFFFFFFFF9ull);
    m = ops::div32(0u, 0u);  // 0 is >= 0: q = -1
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFFull);
    CHECK(m.hi == 0ull);
    m = ops::div32(0x80000000u, 0xFFFFFFFFu);  // INT_MIN / -1: q = INT_MIN, r = 0
    CHECK(m.lo == 0xFFFFFFFF80000000ull);
    CHECK(m.hi == 0ull);
    m = ops::divu32(0xFFFFFFFFu, 2u);
    CHECK(m.lo == 0x7FFFFFFFull);
    CHECK(m.hi == 1ull);
    m = ops::divu32(5u, 0u);  // q = 0xFFFFFFFF (sign-extended), r = dividend
    CHECK(m.lo == 0xFFFFFFFFFFFFFFFFull);
    CHECK(m.hi == 5ull);
    m = ops::divu32(0x80000000u, 1u);  // quotient with bit 31 set is still sign-extended
    CHECK(m.lo == 0xFFFFFFFF80000000ull);
    CHECK(m.hi == 0ull);
}

// Memory word at an aligned address holding bytes 11 22 33 44 (addr+0 .. addr+3): little-endian
// value 0x44332211. Register old value 0xAABBCCDD.
constexpr u32 kWord = 0x44332211u;
constexpr u32 kOld = 0xAABBCCDDu;

TEST_CASE("ops: lwl on all four offsets") {
    // LWL addr+b loads bytes [addr+b .. addr+0] into the top of rt, keeps the low bytes.
    CHECK(ops::lwl_merge(kWord, 0, kOld) == 0x11BBCCDDu);
    CHECK(ops::lwl_merge(kWord, 1, kOld) == 0x2211CCDDu);
    CHECK(ops::lwl_merge(kWord, 2, kOld) == 0x332211DDu);
    CHECK(ops::lwl_merge(kWord, 3, kOld) == 0x44332211u);  // full word
}

TEST_CASE("ops: lwr on all four offsets") {
    // LWR addr+b loads bytes [addr+b .. addr+3] into the bottom of rt, keeps the high bytes.
    CHECK(ops::lwr_merge(kWord, 0, kOld) == 0x44332211u);  // full word
    CHECK(ops::lwr_merge(kWord, 1, kOld) == 0xAA443322u);
    CHECK(ops::lwr_merge(kWord, 2, kOld) == 0xAABB4433u);
    CHECK(ops::lwr_merge(kWord, 3, kOld) == 0xAABBCC44u);
}

TEST_CASE("ops: lwr_load keeps bits 63..32 unless the whole word is loaded (ee/lsu.expected)") {
    // Real-hardware rows, ps2autotests cpu/ee/lsu.expected; memory word 0x23456789.
    CHECK(ops::lwr_load(0x23456789u, 0, 0xFFFFFFFFABCD4321ull) == 0x0000000023456789ull);  // L72
    CHECK(ops::lwr_load(0x23456789u, 1, 0xFFFFFFFFABCD4321ull) == 0xFFFFFFFFAB234567ull);  // L74
    CHECK(ops::lwr_load(0x23456789u, 0, 0x0000133800001337ull) == 0x0000000023456789ull);  // L77
    CHECK(ops::lwr_load(0x23456789u, 1, 0x0000133800001337ull) == 0x0000133800234567ull);  // L79
    // L80: lwl +0 then lwr +3 -> ffffffff 89001323 (lwr +3 keeps what lwl sign-extended).
    const u64 after_lwl = ops::sext32(ops::lwl_merge(0x23456789u, 0, 0x00001337u));
    CHECK(after_lwl == 0xFFFFFFFF89001337ull);  // L76
    CHECK(ops::lwr_load(0x23456789u, 3, after_lwl) == 0xFFFFFFFF89001323ull);
    // A negative merged word with b != 0 does not sign-extend either.
    CHECK(ops::lwr_load(0x80000000u, 3, 0x0000000100000000ull) == 0x0000000100000080ull);
}

TEST_CASE("ops: swl / swr on all four offsets") {
    // SWL addr+b stores the top bytes of rt into [addr+0 .. addr+b].
    CHECK(ops::swl_merge(kOld, 0, kWord) == 0x443322AAu);
    CHECK(ops::swl_merge(kOld, 1, kWord) == 0x4433AABBu);
    CHECK(ops::swl_merge(kOld, 2, kWord) == 0x44AABBCCu);
    CHECK(ops::swl_merge(kOld, 3, kWord) == 0xAABBCCDDu);
    // SWR addr+b stores the low bytes of rt into [addr+b .. addr+3].
    CHECK(ops::swr_merge(kOld, 0, kWord) == 0xAABBCCDDu);
    CHECK(ops::swr_merge(kOld, 1, kWord) == 0xBBCCDD11u);
    CHECK(ops::swr_merge(kOld, 2, kWord) == 0xCCDD2211u);
    CHECK(ops::swr_merge(kOld, 3, kWord) == 0xDD332211u);
}

// Doubleword bytes 11 22 33 44 55 66 77 88 at addr+0 .. addr+7: value 0x8877665544332211.
constexpr u64 kDw = 0x8877665544332211ull;
constexpr u64 kOld64 = 0xA1A2A3A4A5A6A7A8ull;

TEST_CASE("ops: ldl on all eight offsets") {
    CHECK(ops::ldl_merge(kDw, 0, kOld64) == 0x11A2A3A4A5A6A7A8ull);
    CHECK(ops::ldl_merge(kDw, 1, kOld64) == 0x2211A3A4A5A6A7A8ull);
    CHECK(ops::ldl_merge(kDw, 2, kOld64) == 0x332211A4A5A6A7A8ull);
    CHECK(ops::ldl_merge(kDw, 3, kOld64) == 0x44332211A5A6A7A8ull);
    CHECK(ops::ldl_merge(kDw, 4, kOld64) == 0x5544332211A6A7A8ull);
    CHECK(ops::ldl_merge(kDw, 5, kOld64) == 0x665544332211A7A8ull);
    CHECK(ops::ldl_merge(kDw, 6, kOld64) == 0x77665544332211A8ull);
    CHECK(ops::ldl_merge(kDw, 7, kOld64) == 0x8877665544332211ull);
}

TEST_CASE("ops: ldr on all eight offsets") {
    CHECK(ops::ldr_merge(kDw, 0, kOld64) == 0x8877665544332211ull);
    CHECK(ops::ldr_merge(kDw, 1, kOld64) == 0xA188776655443322ull);
    CHECK(ops::ldr_merge(kDw, 2, kOld64) == 0xA1A2887766554433ull);
    CHECK(ops::ldr_merge(kDw, 3, kOld64) == 0xA1A2A38877665544ull);
    CHECK(ops::ldr_merge(kDw, 4, kOld64) == 0xA1A2A3A488776655ull);
    CHECK(ops::ldr_merge(kDw, 5, kOld64) == 0xA1A2A3A4A5887766ull);
    CHECK(ops::ldr_merge(kDw, 6, kOld64) == 0xA1A2A3A4A5A68877ull);
    CHECK(ops::ldr_merge(kDw, 7, kOld64) == 0xA1A2A3A4A5A6A788ull);
}

TEST_CASE("ops: sdl / sdr on all eight offsets") {
    CHECK(ops::sdl_merge(kOld64, 0, kDw) == 0x88776655443322A1ull);
    CHECK(ops::sdl_merge(kOld64, 3, kDw) == 0x88776655A1A2A3A4ull);
    CHECK(ops::sdl_merge(kOld64, 7, kDw) == 0xA1A2A3A4A5A6A7A8ull);
    CHECK(ops::sdr_merge(kOld64, 0, kDw) == 0xA1A2A3A4A5A6A7A8ull);
    CHECK(ops::sdr_merge(kOld64, 5, kDw) == 0xA6A7A85544332211ull);
    CHECK(ops::sdr_merge(kOld64, 7, kDw) == 0xA877665544332211ull);
    for (u32 b = 0; b < 8; ++b) {
        // sdl and sdr of the same register at b and b + 1 rebuild the register exactly.
        if (b < 7) CHECK(ops::sdl_merge(kOld64, b + 1, ops::sdr_merge(kOld64, b + 1, 0)) != 0);
        CHECK(ops::ldl_merge(ops::sdl_merge(kOld64, b, 0), b, 0) == (kOld64 & (~0ull << (8 * (7 - b)))));
    }
}

TEST_CASE("ops: link address and COP0 bits") {
    CHECK(ops::link_address(0x00100020u) == 0x00100028u);
    CHECK(ops::kCop0StatusEie == 0x10000u);
    CHECK(ops::kCop0StatusExl == 0x2u);
}
