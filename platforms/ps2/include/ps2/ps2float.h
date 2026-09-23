// PS2 float: the ONE float contract shared by COP1 (EE FPU) and both VUs.
//
// Guest state is `struct ps2float { u32 bits; }` -- a POD bit pattern, never a
// host float. Rules (ps2tek "Floating Point Unit", refined by the real-hardware
// recordings in third_party/ps2autotests/tests/cpu/ee_fpu/*.expected, ISC; the
// rows are embedded in tests/unit/cop1_test.cpp):
//   - no NaN, no Inf, no denormals.
//   - exponent field 0 (bits [30:23]) => the value is a signed zero (the
//     mantissa bits are ignored by arithmetic).
//   - exponent field 0xFF is an ordinary exponent: 0x7F800001 is
//     2^128 * (1 + 2^-23) and passes through arithmetic unchanged
//     ("add CF_MAX_EXP, CF_ONE: 7f800001", "mul CF_ONE, CF_MAX_EXP: 7f800001").
//     The largest magnitude is 0x7FFFFFFF ("MAX").
//   - add/sub/mul round toward zero; see the per-op notes for div/sqrt/rsqrt.
//   - overflow (magnitude >= 2^129) clamps to +-MAX (sign kept) and sets O.
//   - underflow (magnitude too small to represent as a normal) flushes to
//     signed zero and sets U.
//
// Flags: Z (zero result), S (sign/negative result), U (underflow),
// O (overflow), I (invalid: 0/0, sqrt of a negative...), D (divide by zero).
// (Which of these reach COP1's FCR31 is decided by the caller, ps2/r5900_ops.h.)
//
// Implementation notes (read before touching this file):
//   - Every op flushes exponent-0 inputs to signed zero before doing any
//     math, so a caller can feed raw guest register bits straight in. It does
//     NOT clamp exponent-0xFF inputs (sanitize() does, and is kept as a
//     utility, but the ops no longer call it: hardware keeps those values).
//   - PURE INTEGER ARITHMETIC, no host float at all. Each op unpacks
//     (sign, biased exponent, 24-bit mantissa with the implicit 1), forms the
//     result as a wide integer times a power of two and `normalize()`
//     truncates toward zero to 24 bits by shifting (normalize_rn() rounds to
//     nearest). This is what makes results identical host to host
//     (determinism rule) and immune to compiler/MXCSR rounding surprises (an
//     earlier host-float design was miscompiled by GCC 13 hoisting `ldmxcsr`).
//   - add/sub: the smaller operand is aligned onto the larger one's mantissa
//     plus 64 guard bits; bits shifted out beyond that are DROPPED, not kept
//     as a sticky bit. Hardware: "sub CF_MAX, CF_ONE: 7fffffff" and
//     "add CF_MIN, CF_ONE: ffffffff" (arithmetic.expected) -- an exact
//     round-toward-zero would give 7ffffffe / fffffffe. UNVERIFIED: the guard
//     width; every hardware row with dropped bits has an exponent difference
//     of 128, so any width 0..127 fits the data. 64 keeps the pre-existing
//     exact results for every smaller difference.
//   - mul(a, b): b is the multiplier (COP1 ft). The product is exact except
//     that it is one unit (2^-46 of the mantissa product) short whenever bit 1
//     of b's mantissa is set: "mul CF_ONE, CF_MAX_MANTISSA: 3ffffffe" but
//     "mul CF_MAX_MANTISSA, CF_ONE: 3fffffff", "mul CF_ONE, CF_MAX: 7ffffffe"
//     (muldiv.expected). That is the signature of a radix-4 Booth multiplier
//     whose lowest negative partial product loses its +1 completion bit.
//     UNVERIFIED: whether completion bits of higher Booth digits (columns 2
//     to 20) are lost too -- the data only rules out column 22 and above
//     ("mul 3.0, 3.0" and "mul 1.0, 1.0" are exact).
//   - div(a, b) = a * r truncated, where r = 1/b rounded to NEAREST 24 bits
//     (exact integer product, exponent range unbounded for r). Hardware:
//     "div CF_ONE, CF_MAX_MANTISSA: 3f000001" (an exact truncated quotient
//     is 3f000000). This replaces the old "known deviation: exact divide"; the
//     same rule reproduces every div and rsqrt row.
//   - sqrt rounds to NEAREST: "sqrt 7fffffff: 5fb504f3", "sqrt
//     CF_MAX_MANTISSA: 3fb504f3" (truncation gives ...f2); sqrt(-0) = +0
//     ("sqrt 80000000/-0.00: 00000000/+0.00", sqrt.expected).
//   - rsqrt(a, b) = div(a, sqrt(|b|)) with the two rules above: "rsqrt
//     3f800000, 41c80000: 3e4ccccd", "rsqrt CF_MAX, CF_MAX: 5fb504f2", "rsqrt
//     CF_ONE, CF_MAX_EXP: 1f800000". For b == 0 that is a divide by +0, so the
//     result sign is sign(a) ("rsqrt 80000000, 00000000: ffffffff", "rsqrt
//     00000000, 80000000: 7fffffff").
//   - Underflow vs. exact zero: a result of exactly zero (e.g. x + (-x)) and
//     a result that *should* be a tiny nonzero value but cannot be
//     represented without denormals are different things -- only the latter
//     sets U. Any result below 2^-126 is U and flushes to signed zero.
//   - madd/msub are NEVER fused: they are `add(acc, mul(a, b))` /
//     `sub(acc, mul(a, b))`, so the product is independently truncated to a
//     ps2float before the add/sub truncates again. The flags reported are
//     the bitwise OR of both steps' flags. Exception, from hardware: when the
//     product overflows, the result is the clamped product (negated for
//     msub) whatever the accumulator holds: "madd (ffffffff) 7fffffff,
//     7fffffff: 7fffffff", "msub (7fffffff) 7fffffff, 7fffffff: ffffffff".
//   - max/min compare the raw bit patterns as sign-magnitude integers with
//     -0 < +0 and return the chosen operand's bits untouched (denormal bits
//     included): "min 00000000, 80000000: 80000000", "min CF_MIN_EXP,
//     CF_ONE: 00000001". lt/le/eq treat every exponent-0 value as zero (+0 ==
//     -0 == 0x00000001) and order everything else by raw magnitude, exponent
//     0xFF included ("lt 7f800000, 7f800001: true", compare.expected).
//   - VU caveat: all hardware evidence above is from the EE FPU (COP1). The
//     VU float units (M1.7) must re-derive from the VU tests before relying on
//     the div/sqrt/mul details here.
//   - Host `float`/`double` are used only as scratch inside ftoi/to_host;
//     guest state is always the `ps2float` POD.
#pragma once
#include <bit>
#include <limits>

#include "common/types.h"

namespace ps2 {

/// Guest (PS2) 32-bit float bit pattern. Never a host float.
struct ps2float {
    u32 bits;
};

namespace ps2f {

inline constexpr u32 kMaxPos = 0x7FFFFFFFu;
inline constexpr u32 kMaxNeg = 0xFFFFFFFFu;
inline constexpr u32 kSignBit = 0x80000000u;
inline constexpr u32 kOne = 0x3F800000u;

/// Bitmask flags produced by an op. Unscoped so `Z | S` etc. work directly.
enum Flag : u8 {
    Z = 1,   // zero result
    S = 2,   // sign bit set (negative result)
    U = 4,   // underflow (flushed to zero)
    O = 8,   // overflow (clamped to +-MAX)
    I = 16,  // invalid operation
    D = 32,  // divide by zero
};

struct Result {
    ps2float v;
    u8 flags;
};

/// Clamp a raw bit pattern into the PS2 float domain: exponent 0 -> signed
/// zero, exponent 0xFF -> signed MAX, anything else unchanged. A utility for
/// host-float conversion (from_host, ftoi); the arithmetic ops only flush
/// exponent 0 and keep exponent-0xFF values (file header).
constexpr ps2float sanitize(ps2float x) {
    const u32 sign = x.bits & kSignBit;
    const u32 exp = (x.bits >> 23) & 0xFFu;
    if (exp == 0u) return ps2float{sign};
    if (exp == 0xFFu) return ps2float{sign | kMaxPos};
    return x;
}

/// PS2 MAX <-> host FLT_MAX (a real finite host value; the raw PS2 MAX bit
/// pattern is a host NaN encoding, so this is never a plain bit_cast).
constexpr float to_host(ps2float x) {
    const u32 exp = (x.bits >> 23) & 0xFFu;
    if (exp == 0xFFu) {
        const bool neg = (x.bits & kSignBit) != 0;
        return neg ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
    }
    return std::bit_cast<float>(x.bits);
}

/// Host float -> ps2float. Host NaN/Inf map to signed MAX, host denormals
/// (and exact zero) map to signed zero, matching sanitize()'s two special
/// cases exactly (a host NaN or Inf has exponent field 0xFF; a host
/// denormal or exact zero has exponent field 0).
constexpr ps2float from_host(float f) {
    return sanitize(ps2float{std::bit_cast<u32>(f)});
}

namespace detail {
/// Comparison key for lt/le/eq: every exponent-0 value (either sign) maps to
/// 0, everything else to its signed raw magnitude (exponent 0xFF included).
/// Not part of the public API.
constexpr s64 cmp_key(ps2float x) {
    const u32 mag = x.bits & 0x7FFFFFFFu;
    if ((mag >> 23) == 0u) return 0;
    const bool neg = (x.bits & kSignBit) != 0;
    return neg ? -static_cast<s64>(mag) : static_cast<s64>(mag);
}
/// Ordering key for max/min: raw sign-magnitude with -0 < +0 (one-to-one on
/// bit patterns). Not part of the public API.
constexpr s64 order_key(ps2float x) {
    const u32 mag = x.bits & 0x7FFFFFFFu;
    return (x.bits & kSignBit) != 0 ? -static_cast<s64>(mag) - 1 : static_cast<s64>(mag);
}
}  // namespace detail

constexpr bool lt(ps2float a, ps2float b) {
    return detail::cmp_key(a) < detail::cmp_key(b);
}
constexpr bool le(ps2float a, ps2float b) {
    return detail::cmp_key(a) <= detail::cmp_key(b);
}
constexpr bool eq(ps2float a, ps2float b) {
    return detail::cmp_key(a) == detail::cmp_key(b);
}
/// COP1 MAX.S: the larger operand's raw bits (see the file header).
constexpr ps2float max(ps2float a, ps2float b) {
    return detail::order_key(a) >= detail::order_key(b) ? a : b;
}
/// COP1 MIN.S: the smaller operand's raw bits (see the file header).
constexpr ps2float min(ps2float a, ps2float b) {
    return detail::order_key(a) <= detail::order_key(b) ? a : b;
}

/// Truncate-toward-zero, saturating float -> int conversion (FTOI0/4/12/15,
/// CVT.W.S). `shift` is one of {0, 4, 12, 15}: the value is scaled by 2^shift
/// before truncation. The scale-then-truncate is done in double precision,
/// which is exact for every representable ps2float times 2^15, so this needs
/// no host rounding-mode control.
constexpr s32 ftoi(ps2float x, unsigned shift) {
    const float f = to_host(sanitize(x));
    const double scaled = static_cast<double>(f) * static_cast<double>(u64{1} << shift);
    if (scaled >= static_cast<double>(std::numeric_limits<s32>::max())) return std::numeric_limits<s32>::max();
    if (scaled <= static_cast<double>(std::numeric_limits<s32>::min())) return std::numeric_limits<s32>::min();
    return static_cast<s32>(scaled);
}

/// Int -> float, i / 2^shift, truncated toward zero to the 24-bit ps2float
/// mantissa (ITOF0/4/12/15, CVT.S.W). The scaled integer is exact in double
/// and goes through the same narrowing step as the arithmetic ops.
ps2float itof(s32 i, unsigned shift);

/// Flushes exponent-0 inputs, adds exactly on a 64-guard-bit window, truncates
/// toward zero. See the file header for the dropped-bits rule.
Result add(ps2float a, ps2float b);
Result sub(ps2float a, ps2float b);
/// b is the multiplier (COP1 ft); see the file header for the Booth rule.
Result mul(ps2float a, ps2float b);
/// b == 0 && a != 0 -> D flag, result +-MAX, sign = sign(a) xor sign(b).
/// a == 0 && b == 0 -> I flag, result +-MAX, same sign rule.
/// Otherwise a * (1/b rounded to nearest), truncated (file header).
Result div(ps2float a, ps2float b);
/// Rounded to nearest. sqrt of a negative (nonzero) input uses |x| and sets
/// the I flag; sqrt(+-0) == +0 with no flag.
Result sqrt(ps2float a);
/// a / sqrt(|b|) exactly as div(a, sqrt(|b|)). b == 0 -> a divide by +0 (D,
/// or I when a == 0 too; result sign = sign(a)). b < 0 -> I flag as well.
Result rsqrt(ps2float a, ps2float b);
/// = add(acc, mul(a, b)) with two independent truncations, never fused; an
/// overflowing product is the result (file header).
Result madd(ps2float acc, ps2float a, ps2float b);
/// = sub(acc, mul(a, b)) with two independent truncations, never fused; an
/// overflowing product, negated, is the result (file header).
Result msub(ps2float acc, ps2float a, ps2float b);

/// Host FP environment hook. The implementation is MXCSR-independent (see
/// the file header), so this is a no-op kept for the API; call once at
/// start-up anyway so a future host-dependent fast path has a single place
/// to configure itself.
void init_host_env();
/// True iff the host FP environment is acceptable. Always true today.
bool host_env_ok();

}  // namespace ps2f
}  // namespace ps2
