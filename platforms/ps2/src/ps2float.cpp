#include "ps2/ps2float.h"

// Implementation: PURE INTEGER ARITHMETIC. No host float, no MXCSR, nothing
// the compiler can re-round. Every op unpacks (sign, biased exponent, 24-bit
// mantissa with the implicit 1), forms the result as a wide integer with a
// power-of-two scale, and `normalize()` truncates it toward zero to 24 bits (a
// right shift drops the low bits, which IS round-toward-zero for a magnitude);
// `normalize_rn()` rounds to nearest instead (sqrt, and the reciprocal inside
// div). Exponent 0xFF is an ordinary exponent. Results at or above 2^129 clamp
// to signed MAX with O; results below 2^-126 flush to signed zero with U. The
// hardware rows behind every rule are cited in ps2float.h.

namespace ps2::ps2f {

namespace detail {

using u128i = unsigned __int128;

struct Unpacked {
    bool neg;
    u32 exp;  // biased, 0 for zero, 1..255 otherwise (255 is an ordinary exponent)
    u32 mant; // 24 bits with the implicit 1, 0 for zero
};

/// Exponent-0 bit patterns are signed zeros to every op; nothing else changes.
constexpr Unpacked unpack(ps2float x) {
    Unpacked u{};
    u.neg = (x.bits & kSignBit) != 0;
    u.exp = (x.bits >> 23) & 0xFFu;
    u.mant = (u.exp == 0u) ? 0u : ((x.bits & 0x7FFFFFu) | 0x800000u);
    return u;
}

constexpr bool is_zero(const Unpacked& u) {
    return u.exp == 0u;
}

constexpr ps2float signed_zero(bool neg) {
    return ps2float{neg ? kSignBit : 0u};
}

constexpr Result zero_result(bool neg, u8 extra) {
    return Result{signed_zero(neg), static_cast<u8>(Flag::Z | (neg ? Flag::S : 0) | extra)};
}

constexpr Result max_result(bool neg) {
    return Result{ps2float{neg ? kMaxNeg : kMaxPos}, static_cast<u8>(Flag::O | (neg ? Flag::S : 0))};
}

/// Index of the highest set bit; v must be nonzero.
constexpr int top_bit(u128i v) {
    const u64 hi = static_cast<u64>(v >> 64);
    const u64 lo = static_cast<u64>(v);
    if (hi) return 127 - __builtin_clzll(hi);
    return 63 - __builtin_clzll(lo);
}

/// Packs a 24-bit mantissa (implicit 1 set) at unbiased exponent `unbiased`,
/// applying the overflow clamp and the underflow flush.
constexpr Result pack(bool neg, u32 m24, s64 unbiased) {
    const s64 biased = unbiased + 127;
    if (biased > 255) return max_result(neg);
    if (biased <= 0) return Result{signed_zero(neg), static_cast<u8>(Flag::U | Flag::Z | (neg ? Flag::S : 0))};
    const u32 bits = (neg ? kSignBit : 0u) | (static_cast<u32>(biased) << 23) | (m24 & 0x7FFFFFu);
    return Result{ps2float{bits}, static_cast<u8>(neg ? Flag::S : 0)};
}

/// value = mag * 2^(scale - 23) where mag is an exact integer magnitude
/// (the -23 makes a 24-bit mag with scale == biased exponent - 127 land on
/// the usual 1.m * 2^(exp-127) form). Truncates toward zero to 24 bits.
constexpr Result normalize(bool neg, u128i mag, s64 scale) {
    if (mag == 0) return zero_result(neg, 0);
    const int p = top_bit(mag);  // mag in [2^p, 2^(p+1))
    const s64 unbiased = static_cast<s64>(p) + scale - 23;
    u32 m24;
    if (p >= 23)
        m24 = static_cast<u32>(mag >> (p - 23));
    else
        m24 = static_cast<u32>(mag << (23 - p));
    return pack(neg, m24, unbiased);
}

/// As normalize(), but rounds to nearest (ties to even). `inexact` says the
/// true value lies strictly above mag * 2^(scale - 23) (a remainder that mag
/// does not carry). Ties cannot arise from the callers (an inexact root or
/// reciprocal is never exactly halfway), so the tie rule is moot.
constexpr Result normalize_rn(bool neg, u128i mag, s64 scale, bool inexact) {
    if (mag == 0) return zero_result(neg, 0);
    const int p = top_bit(mag);
    s64 unbiased = static_cast<s64>(p) + scale - 23;
    u32 m24;
    if (p >= 24) {
        m24 = static_cast<u32>(mag >> (p - 23));
        const bool guard = ((mag >> (p - 24)) & 1u) != 0;
        const bool rest = inexact || (mag & ((u128i{1} << (p - 24)) - 1u)) != 0;
        if (guard && (rest || (m24 & 1u))) ++m24;
    } else {
        // Every bit of mag fits; the only remainder is `inexact`, below half an ulp.
        m24 = static_cast<u32>(mag << (23 - p));
    }
    if (m24 >> 24) {  // rounded up across a power of two
        m24 >>= 1;
        ++unbiased;
    }
    return pack(neg, m24, unbiased);
}

constexpr u128i isqrt(u128i n) {
    u128i x = 0;
    u128i bit = u128i{1} << 126;
    while (bit > n) bit >>= 2;
    while (bit) {
        if (n >= x + bit) {
            n -= x + bit;
            x = (x >> 1) + bit;
        } else {
            x >>= 1;
        }
        bit >>= 2;
    }
    return x;
}

/// Shared add/sub core: computes a + (negate_b ? -b : b).
constexpr Result add_core(Unpacked a, Unpacked b, bool negate_b) {
    b.neg ^= negate_b;
    if (is_zero(a) && is_zero(b)) {
        // (+0)+(+0)=+0, (-0)+(-0)=-0, mixed = +0 ("add 80000000, 00000000: 00000000")
        return zero_result(a.neg && b.neg, 0);
    }
    if (is_zero(a)) return normalize(b.neg, b.mant, static_cast<s64>(b.exp) - 127);
    if (is_zero(b)) return normalize(a.neg, a.mant, static_cast<s64>(a.exp) - 127);
    if (a.exp < b.exp) {
        const Unpacked t = a;
        a = b;
        b = t;
    }
    const u32 diff = a.exp - b.exp;
    // Both mantissas on a common scale: A carries 64 guard bits, B is shifted
    // right by the exponent difference and whatever falls below the 64 guard
    // bits is dropped (no sticky unit: hardware "sub CF_MAX, CF_ONE:
    // 7fffffff"). UNVERIFIED: the guard width (ps2float.h).
    const u128i A = u128i{a.mant} << 64;
    const u128i B = (diff <= 64) ? (u128i{b.mant} << (64 - diff)) : u128i{0};
    bool neg;
    u128i R;
    if (a.neg == b.neg) {
        R = A + B;
        neg = a.neg;
    } else if (A >= B) {
        R = A - B;
        neg = a.neg;
    } else {
        R = B - A;
        neg = b.neg;
    }
    if (R == 0) return zero_result(false, 0);
    return normalize(neg, R, static_cast<s64>(a.exp) - 127 - 64);
}

}  // namespace detail

Result add(ps2float a, ps2float b) {
    return detail::add_core(detail::unpack(a), detail::unpack(b), false);
}

Result sub(ps2float a, ps2float b) {
    return detail::add_core(detail::unpack(a), detail::unpack(b), true);
}

Result mul(ps2float a, ps2float b) {
    const auto ua = detail::unpack(a);
    const auto ub = detail::unpack(b);
    const bool neg = ua.neg != ub.neg;
    if (detail::is_zero(ua) || detail::is_zero(ub)) return detail::zero_result(neg, 0);
    // (ma * 2^(ea-127-23)) * (mb * 2^(eb-127-23)) = (ma*mb) * 2^(ea+eb-254-23-23)
    detail::u128i R = detail::u128i{ua.mant} * ub.mant;
    // Booth digit 0 of the multiplier is negative iff its bit 1 is set; that
    // partial product's +1 completion is lost ("mul CF_ONE, CF_MAX_MANTISSA:
    // 3ffffffe"). UNVERIFIED: higher digits (ps2float.h).
    if (ub.mant & 2u) R -= 1u;
    return detail::normalize(neg, R, static_cast<s64>(ua.exp) + ub.exp - 254 - 23);
}

Result div(ps2float a, ps2float b) {
    const auto ua = detail::unpack(a);
    const auto ub = detail::unpack(b);
    const bool neg = ua.neg != ub.neg;
    if (detail::is_zero(ub)) {
        const u8 f = static_cast<u8>((detail::is_zero(ua) ? Flag::I : Flag::D) | (neg ? Flag::S : 0));
        return Result{ps2float{neg ? kMaxNeg : kMaxPos}, f};
    }
    if (detail::is_zero(ua)) return detail::zero_result(neg, 0);
    // r = 1/mb rounded to nearest 24 bits: T = floor(2^48 / mb) lies in
    // [2^24, 2^25] because mb is in [2^23, 2^24); T == 2^25 only for
    // mb == 2^23, which is exact. rm * 2^(sh - 48) ~= 1 / mb.
    const u64 num = u64{1} << 48;
    const u64 T = num / ub.mant;
    const u64 rem = num % ub.mant;
    u64 rm;
    s64 sh;
    if (T >> 25) {
        rm = T >> 2;
        sh = 2;
    } else {
        rm = T >> 1;
        sh = 1;
        const bool guard = (T & 1u) != 0;
        if (guard && (rem != 0 || (rm & 1u))) ++rm;
        if (rm >> 24) {
            rm >>= 1;
            ++sh;
        }
    }
    // a * r = ma * 2^(ea-150) * rm * 2^(sh-48) * 2^(150-eb) = (ma*rm) * 2^(ea-eb+sh-48),
    // truncated ("div CF_ONE, CF_MAX_MANTISSA: 3f000001").
    const detail::u128i R = detail::u128i{ua.mant} * rm;
    return detail::normalize(neg, R, static_cast<s64>(ua.exp) - ub.exp + sh - 25);
}

Result sqrt(ps2float a) {
    auto ua = detail::unpack(a);
    u8 extra = 0;
    if (ua.neg && !detail::is_zero(ua)) extra |= Flag::I;  // use |x|
    // sqrt(+-0) and sqrt(-x) are positive ("sqrt 80000000/-0.00: 00000000/+0.00").
    ua.neg = false;
    if (detail::is_zero(ua)) return detail::zero_result(false, extra);
    // value = m * 2^E with E = exp - 150. Make E even, then
    // sqrt(m * 2^E) = sqrt(m << 64) * 2^((E - 64) / 2); the floor root plus an
    // "inexact" bit is enough to round to nearest ("sqrt 7fffffff: 5fb504f3").
    s64 E = static_cast<s64>(ua.exp) - 150;
    detail::u128i m = ua.mant;
    if (E & 1) {
        m <<= 1;
        E -= 1;
    }
    const detail::u128i n = m << 64;
    const detail::u128i R = detail::isqrt(n);
    Result r = detail::normalize_rn(false, R, (E - 64) / 2 + 23, R * R != n);
    r.flags = static_cast<u8>(r.flags | extra);
    return r;
}

Result rsqrt(ps2float a, ps2float b) {
    // Exactly div(a, sqrt(|b|)): reproduces every rsqrt row of sqrt.expected,
    // including the b == 0 sign (a divide by +0 keeps sign(a)).
    const Result sq = sqrt(b);  // sets I for a negative nonzero b
    const Result d = div(a, sq.v);
    return Result{d.v, static_cast<u8>((sq.flags & Flag::I) | d.flags)};
}

Result madd(ps2float acc, ps2float a, ps2float b) {
    const Result m = mul(a, b);
    if (m.flags & Flag::O) return m;  // "madd (ffffffff) 7fffffff, 7fffffff: 7fffffff"
    const Result s = add(acc, m.v);
    return Result{s.v, static_cast<u8>(m.flags | s.flags)};
}

Result msub(ps2float acc, ps2float a, ps2float b) {
    const Result m = mul(a, b);
    if (m.flags & Flag::O) {  // "msub (7fffffff) 7fffffff, 7fffffff: ffffffff"
        const bool neg = (m.v.bits & kSignBit) == 0;
        return Result{ps2float{m.v.bits ^ kSignBit}, static_cast<u8>(Flag::O | (neg ? Flag::S : 0))};
    }
    const Result s = sub(acc, m.v);
    return Result{s.v, static_cast<u8>(m.flags | s.flags)};
}

ps2float itof(s32 i, unsigned shift) {
    if (i == 0) return ps2float{0};
    const bool neg = i < 0;
    const u64 mag = neg ? (u64{0} - static_cast<u64>(static_cast<s64>(i))) : static_cast<u64>(i);
    // value = mag * 2^(-shift) = mag * 2^((23 - shift) - 23)
    return detail::normalize(neg, mag, 23 - static_cast<s64>(shift)).v;
}

void init_host_env() {
    // Nothing to configure: the implementation never touches host floats.
}

bool host_env_ok() {
    return true;
}

}  // namespace ps2::ps2f
