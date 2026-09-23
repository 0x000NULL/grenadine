// R5900 integer semantics shared by the fallback interpreter and the emitted C++ (stage 4).
//
// Every non-trivial rule the interpreter implements lives here exactly once, as a header-only
// pure function over plain integers (no Ctx, no memory): sign extension of 32-bit results, shift
// amount masking, MULT/DIV/MADD result placement and the divide-by-zero convention, the
// little-endian LWL/LWR/LDL/LDR/SWL/SWR/SDL/SDR merges, and the SA transfers. The interpreter
// (platforms/ps2/src/interp.cpp) calls these; the emitter (src/emit) renders calls to the same
// functions into generated code. Interpreter/translator parity of these rules therefore holds by
// construction, and tests/unit/r5900_ops_test.cpp pins the tricky ones down directly.
//
// Sources: public MIPS III / R5900 knowledge and ps2tek ("EE Registers": 128-bit GPRs whose upper
// half only the 128-bit instructions touch). Memory is *not* accessed here: callers read the
// aligned word/doubleword with the runtime helpers and pass it in together with the low address
// bits.
#pragma once
#include "common/types.h"

namespace ps2::ops {

// ------------------------------------------------------------------------------ sign helpers
constexpr u64 sext8(u8 v) { return static_cast<u64>(static_cast<s64>(static_cast<s8>(v))); }
constexpr u64 sext16(u16 v) { return static_cast<u64>(static_cast<s64>(static_cast<s16>(v))); }
constexpr u64 sext32(u32 v) { return static_cast<u64>(static_cast<s64>(static_cast<s32>(v))); }
constexpr u32 lo32(u64 v) { return static_cast<u32>(v); }
constexpr u32 hi32(u64 v) { return static_cast<u32>(v >> 32); }

// ------------------------------------------------------------------------ 32-bit ALU results
// 32-bit results are sign-extended from bit 31 into the low 64 bits of the destination. The
// trapping forms (ADD/ADDI/SUB) do not raise the integer-overflow exception (interp.cpp header).
constexpr u64 add32(u32 a, u32 b) { return sext32(a + b); }
constexpr u64 sub32(u32 a, u32 b) { return sext32(a - b); }
/// LUI: the 16-bit immediate goes to bits 31..16, then the 32-bit result is sign-extended.
constexpr u64 lui(u32 imm16) { return sext32((imm16 & 0xFFFFu) << 16); }

// ----------------------------------------------------------------------- 64-bit ALU results
constexpr u64 add64(u64 a, u64 b) { return a + b; }
constexpr u64 sub64(u64 a, u64 b) { return a - b; }
/// SLT family: full 64-bit compare, result 0 or 1 (never sign-extended: it is a 64-bit op).
constexpr u64 slt64(u64 a, u64 b) { return static_cast<s64>(a) < static_cast<s64>(b) ? 1u : 0u; }
constexpr u64 sltu64(u64 a, u64 b) { return a < b ? 1u : 0u; }

// ------------------------------------------------------------------------------------ shifts
// The amount is masked to 5 (32-bit) or 6 (64-bit) bits, which makes the immediate forms
// (sa is 0..31) and the variable forms (low bits of rs) one function each.
constexpr u64 sll32(u32 v, u32 amt) { return sext32(v << (amt & 31u)); }
constexpr u64 srl32(u32 v, u32 amt) { return sext32(v >> (amt & 31u)); }
constexpr u64 sra32(u32 v, u32 amt) {
    return sext32(static_cast<u32>(static_cast<s32>(v) >> (amt & 31u)));
}
constexpr u64 dsll(u64 v, u32 amt) { return v << (amt & 63u); }
constexpr u64 dsrl(u64 v, u32 amt) { return v >> (amt & 63u); }
constexpr u64 dsra(u64 v, u32 amt) { return static_cast<u64>(static_cast<s64>(v) >> (amt & 63u)); }
/// DSLL32/DSRL32/DSRA32: shift by sa + 32.
constexpr u64 dsll32(u64 v, u32 sa) { return dsll(v, (sa & 31u) + 32u); }
constexpr u64 dsrl32(u64 v, u32 sa) { return dsrl(v, (sa & 31u) + 32u); }
constexpr u64 dsra32(u64 v, u32 sa) { return dsra(v, (sa & 31u) + 32u); }

// --------------------------------------------------------------------------------- SA register
// SA holds the QFSRV funnel-shift amount as a 4-bit *byte* count (0..15). Recorded on hardware
// (ps2autotests cpu/ee_simd/funnel.expected): MTSA of 1 / 8 / 16 / 0xFFFF reads back through
// MFSA as 1 / 8 / 0 / 15, MTSAB 15 reads back 15, MTSAH 7 reads back 14, and QFSRV after
// MTSA 1 or MTSAB 1 shifts by one byte.
/// MTSA: SA = rs & 15.
constexpr u32 mtsa(u32 rs) { return rs & 0xFu; }
/// MTSAB: byte shift amount, SA = (rs ^ imm) & 15.
constexpr u32 mtsab(u32 rs, u32 imm) { return (rs ^ imm) & 0xFu; }
/// MTSAH: halfword shift amount, in bytes: SA = ((rs ^ imm) & 7) * 2.
constexpr u32 mtsah(u32 rs, u32 imm) { return ((rs ^ imm) & 0x7u) << 1; }

// ---------------------------------------------------------------------------- multiply / divide
/// LO/HI as the 64-bit values the instruction writes into its lane (d[0] for the classic
/// pipeline, d[1] for the MULT1/DIV1 family). Both halves are 32-bit results, sign-extended.
struct MulDiv {
    u64 lo;
    u64 hi;
};

/// MULT: rs * rt as signed 32-bit operands; LO = low word, HI = high word (sign-extended). The
/// R5900 also copies LO into rd when rd != 0: the caller writes `lo` there.
constexpr MulDiv mult32(u32 a, u32 b) {
    const u64 p = static_cast<u64>(static_cast<s64>(static_cast<s32>(a)) * static_cast<s64>(static_cast<s32>(b)));
    return MulDiv{sext32(lo32(p)), sext32(hi32(p))};
}
/// MULTU: unsigned 32 x 32 -> 64.
constexpr MulDiv multu32(u32 a, u32 b) {
    const u64 p = static_cast<u64>(a) * static_cast<u64>(b);
    return MulDiv{sext32(lo32(p)), sext32(hi32(p))};
}
/// MADD: (HI:LO as a 64-bit value formed from the LOW 32 bits of each) + rs * rt (signed).
/// `hi` / `lo` are those low words of the current lane.
constexpr MulDiv madd32(u32 hi, u32 lo, u32 a, u32 b) {
    const u64 acc = (static_cast<u64>(hi) << 32) | lo;
    const u64 p = acc + static_cast<u64>(static_cast<s64>(static_cast<s32>(a)) * static_cast<s64>(static_cast<s32>(b)));
    return MulDiv{sext32(lo32(p)), sext32(hi32(p))};
}
/// MADDU: as madd32 with an unsigned product.
constexpr MulDiv maddu32(u32 hi, u32 lo, u32 a, u32 b) {
    const u64 acc = (static_cast<u64>(hi) << 32) | lo;
    const u64 p = acc + static_cast<u64>(a) * static_cast<u64>(b);
    return MulDiv{sext32(lo32(p)), sext32(hi32(p))};
}
/// DIV: signed 32-bit divide, LO = quotient, HI = remainder (both sign-extended). Divide by
/// zero: quotient = -1 if the dividend is >= 0 else +1, remainder = dividend. INT_MIN / -1:
/// quotient = INT_MIN, remainder = 0. (Hardware leaves both UNPREDICTABLE; this is the usual
/// emulation convention and keeps the oracle deterministic.)
constexpr MulDiv div32(u32 a_bits, u32 b_bits) {
    const s32 a = static_cast<s32>(a_bits);
    const s32 b = static_cast<s32>(b_bits);
    s32 q = 0;
    s32 r = 0;
    if (b == 0) {
        q = a >= 0 ? -1 : 1;
        r = a;
    } else if (a == INT32_MIN && b == -1) {
        q = INT32_MIN;
        r = 0;
    } else {
        q = a / b;
        r = a % b;
    }
    return MulDiv{sext32(static_cast<u32>(q)), sext32(static_cast<u32>(r))};
}
/// DIVU: unsigned 32-bit divide. Divide by zero: quotient = 0xFFFFFFFF, remainder = dividend.
constexpr MulDiv divu32(u32 a, u32 b) {
    u32 q = 0;
    u32 r = 0;
    if (b == 0) {
        q = 0xFFFFFFFFu;
        r = a;
    } else {
        q = a / b;
        r = a % b;
    }
    return MulDiv{sext32(q), sext32(r)};
}

// ------------------------------------------------------------------------- unaligned accesses
// Little-endian merge tables, indexed by the low address bits. The R5900 is little-endian:
// LWL/LDL take the addressed byte as the MOST significant byte of the result and pull the
// bytes at lower addresses in below it; LWR/LDR take the addressed byte as the LEAST
// significant byte and pull the bytes at higher addresses in above it. The untouched bytes of
// rt (loads) / memory (stores) are kept via the *Keep masks.
//
//   LWL: rt  = (word << kLwlShift[b]) | (rt  & kLwlKeep[b])
//   LWR: rt  = (word >> kLwrShift[b]) | (rt  & kLwrKeep[b])
//   SWL: mem = (rt   >> kLwlShift[b]) | (mem & kSwlKeep[b])
//   SWR: mem = (rt   << kLwrShift[b]) | (mem & kSwrKeep[b])
// with b = addr & 3 and `word`/`mem` the aligned 32-bit word at addr & ~3. b = 3 makes LWL/SWL a
// full-word access, b = 0 makes LWR/SWR one. The 64-bit family is the same shape over 8 bytes.
inline constexpr u32 kLwlShift[4] = {24, 16, 8, 0};
inline constexpr u32 kLwlKeep[4] = {0x00FFFFFFu, 0x0000FFFFu, 0x000000FFu, 0x00000000u};
inline constexpr u32 kLwrShift[4] = {0, 8, 16, 24};
inline constexpr u32 kLwrKeep[4] = {0x00000000u, 0xFF000000u, 0xFFFF0000u, 0xFFFFFF00u};
inline constexpr u32 kSwlKeep[4] = {0xFFFFFF00u, 0xFFFF0000u, 0xFF000000u, 0x00000000u};
inline constexpr u32 kSwrKeep[4] = {0x00000000u, 0x000000FFu, 0x0000FFFFu, 0x00FFFFFFu};

inline constexpr u32 kLdlShift[8] = {56, 48, 40, 32, 24, 16, 8, 0};
inline constexpr u64 kLdlKeep[8] = {0x00FFFFFFFFFFFFFFull, 0x0000FFFFFFFFFFFFull, 0x000000FFFFFFFFFFull,
                                    0x00000000FFFFFFFFull, 0x0000000000FFFFFFull, 0x000000000000FFFFull,
                                    0x00000000000000FFull, 0x0000000000000000ull};
inline constexpr u32 kLdrShift[8] = {0, 8, 16, 24, 32, 40, 48, 56};
inline constexpr u64 kLdrKeep[8] = {0x0000000000000000ull, 0xFF00000000000000ull, 0xFFFF000000000000ull,
                                    0xFFFFFF0000000000ull, 0xFFFFFFFF00000000ull, 0xFFFFFFFFFF000000ull,
                                    0xFFFFFFFFFFFF0000ull, 0xFFFFFFFFFFFFFF00ull};
inline constexpr u64 kSdlKeep[8] = {0xFFFFFFFFFFFFFF00ull, 0xFFFFFFFFFFFF0000ull, 0xFFFFFFFFFF000000ull,
                                    0xFFFFFFFF00000000ull, 0xFFFFFF0000000000ull, 0xFFFF000000000000ull,
                                    0xFF00000000000000ull, 0x0000000000000000ull};
inline constexpr u64 kSdrKeep[8] = {0x0000000000000000ull, 0x00000000000000FFull, 0x000000000000FFFFull,
                                    0x0000000000FFFFFFull, 0x00000000FFFFFFFFull, 0x000000FFFFFFFFFFull,
                                    0x0000FFFFFFFFFFFFull, 0x00FFFFFFFFFFFFFFull};

/// LWL: `word` is the aligned word at addr & ~3, `b` = addr & 3, `old` = low 32 bits of rt. The
/// 32-bit result is then sign-extended by the caller (sext32) like every 32-bit load.
constexpr u32 lwl_merge(u32 word, u32 b, u32 old) {
    return (word << kLwlShift[b & 3u]) | (old & kLwlKeep[b & 3u]);
}
constexpr u32 lwr_merge(u32 word, u32 b, u32 old) {
    return (word >> kLwrShift[b & 3u]) | (old & kLwrKeep[b & 3u]);
}
/// SWL: `reg` = low 32 bits of rt, `mem` = the aligned word at addr & ~3; returns the word to
/// store back at that aligned address.
constexpr u32 swl_merge(u32 reg, u32 b, u32 mem) {
    return (reg >> kLwlShift[b & 3u]) | (mem & kSwlKeep[b & 3u]);
}
constexpr u32 swr_merge(u32 reg, u32 b, u32 mem) {
    return (reg << kLwrShift[b & 3u]) | (mem & kSwrKeep[b & 3u]);
}
/// LDL/LDR: `dw` is the aligned doubleword at addr & ~7, `b` = addr & 7, `old` = rt (64 bits).
constexpr u64 ldl_merge(u64 dw, u32 b, u64 old) {
    return (dw << kLdlShift[b & 7u]) | (old & kLdlKeep[b & 7u]);
}
constexpr u64 ldr_merge(u64 dw, u32 b, u64 old) {
    return (dw >> kLdrShift[b & 7u]) | (old & kLdrKeep[b & 7u]);
}
/// SDL/SDR: `reg` = rt (64 bits), `mem` = the aligned doubleword; returns what to store back.
constexpr u64 sdl_merge(u64 reg, u32 b, u64 mem) {
    return (reg >> kLdlShift[b & 7u]) | (mem & kSdlKeep[b & 7u]);
}
constexpr u64 sdr_merge(u64 reg, u32 b, u64 mem) {
    return (reg << kLdrShift[b & 7u]) | (mem & kSdrKeep[b & 7u]);
}

// ======================================================================= MMI (128-bit lanes)
// The R5900 multimedia extension operates on the full 128-bit GPRs as 4 words / 8 halfwords /
// 16 bytes (recomp::u128: w[i] is bits 32i+31..32i, h[i] bits 16i+15..16i, b[i] bits 8i+7..8i,
// so lane 0 is the least significant lane). Every helper below takes whole u128 values and
// returns the whole 128-bit result: unlike the 32/64-bit ALU, an MMI op writes all 128 bits of
// rd. Pure functions again, so the interpreter and the emitted C++ share one implementation.
//
// Sources: ps2tek's "EE Instruction Decoding" MMI0..MMI3 tables give the inventory; the lane
// semantics are the public R5900 multimedia-instruction definitions. Every helper below was
// then checked against the hardware recordings of the ps2autotests conformance target
// (third_party/ps2autotests, ISC; tests/cpu/ee_simd/{arithmetic,compare,logic,muldiv,shuffle,
// funnel}.expected and tests/cpu/ee/muldiv.expected for the MULT1/DIV1/MADD family): a host
// replay of every row of those drivers through these functions reproduces the .expected files
// byte for byte. That settled three points public text leaves open (PHMADH/PHMSBH odd lanes,
// PHMSBH operand order, PLZCW's untouched upper half) and the SA register's byte-count model.
// The ee_simd ELFs themselves run once the printf path exists (STATUS M1.2/M1.3).
//
// Lane maps (rd lane <- source lane; `rs`/`rt` are the instruction's operands):
//   PEXTLW  w[0]=rt.w[0] w[1]=rs.w[0] w[2]=rt.w[1] w[3]=rs.w[1]      (interleave low words)
//   PEXTUW  w[0]=rt.w[2] w[1]=rs.w[2] w[2]=rt.w[3] w[3]=rs.w[3]      (interleave high words)
//   PPACW   w[0]=rt.w[0] w[1]=rt.w[2] w[2]=rs.w[0] w[3]=rs.w[2]      (even words, rt low half)
//   PEXTLH  h[2i]=rt.h[i]   h[2i+1]=rs.h[i]     i = 0..3
//   PEXTUH  h[2i]=rt.h[4+i] h[2i+1]=rs.h[4+i]   i = 0..3
//   PPACH   h[i]=rt.h[2i]   h[4+i]=rs.h[2i]     i = 0..3
//   PEXTLB  b[2i]=rt.b[i]   b[2i+1]=rs.b[i]     i = 0..7
//   PEXTUB  b[2i]=rt.b[8+i] b[2i+1]=rs.b[8+i]   i = 0..7
//   PPACB   b[i]=rt.b[2i]   b[8+i]=rs.b[2i]     i = 0..7
//   PINTH   h[2i]=rt.h[i]   h[2i+1]=rs.h[4+i]   i = 0..3  (rt low half with rs high half)
//   PINTEH  h[2i]=rt.h[2i]  h[2i+1]=rs.h[2i]    i = 0..3  (even halfwords of both)
//   PCPYLD  d[0]=rt.d[0] d[1]=rs.d[0]           PCPYUD  d[0]=rs.d[1] d[1]=rt.d[1]
//   PCPYH   h[0..3]=rt.h[0] h[4..7]=rt.h[4]
//   PEXEH   h = {rt.h[2], rt.h[1], rt.h[0], rt.h[3], rt.h[6], rt.h[5], rt.h[4], rt.h[7]}
//   PEXCH   h = {rt.h[0], rt.h[2], rt.h[1], rt.h[3], rt.h[4], rt.h[6], rt.h[5], rt.h[7]}
//   PREVH   h = {rt.h[3], rt.h[2], rt.h[1], rt.h[0], rt.h[7], rt.h[6], rt.h[5], rt.h[4]}
//   PEXEW   w = {rt.w[2], rt.w[1], rt.w[0], rt.w[3]}   PEXCW  w = {rt.w[0], rt.w[2], rt.w[1], rt.w[3]}
//   PROT3W  w = {rt.w[1], rt.w[2], rt.w[0], rt.w[3]}
//   PEXT5   per word: 16-bit 1:5:5:5 (a:b:g:r, r in bits 4..0) -> 32-bit a:b:g:r with each
//           5-bit field in the top of its byte: bits 7..3 = r, 15..11 = g, 23..19 = b, 31 = a
//   PPAC5   the inverse: bits 7..3 -> 4..0, 15..11 -> 9..5, 23..19 -> 14..10, 31 -> 15; the
//           upper 16 bits of each result word are 0
//   PMFHL.LW  w = {LO.w[0], HI.w[0], LO.w[2], HI.w[2]}   PMFHL.UW  w = {LO.w[1], HI.w[1], LO.w[3], HI.w[3]}
//   PMFHL.SLW d[0] = sat32(HI.w[0]:LO.w[0]) d[1] = sat32(HI.w[2]:LO.w[2]) (each sign-extended)
//   PMFHL.LH  h = {LO.h[0], LO.h[2], HI.h[0], HI.h[2], LO.h[4], LO.h[6], HI.h[4], HI.h[6]}
//             (the low halfword of every word of LO then HI, per 64-bit half)
//   PMFHL.SH  same lanes, each source word saturated to signed 16 bits
//   PMTHL.LW  LO.w[0]=rs.w[0] HI.w[0]=rs.w[1] LO.w[2]=rs.w[2] HI.w[2]=rs.w[3]; other HI/LO lanes kept
//
// HI/LO layout (recomp::rt::Ctx: hi/lo are u128, d[0] = the classic HI/LO, d[1] = HI1/LO1):
//   PMULTW / PMULTUW / PMADDW / PMSUBW / PMADDUW use word lanes 0 and 2 of rs and rt. The
//   64-bit product (or accumulate) of lane 0 goes to d[0] of rd, and its low word sign-extended
//   to LO.d[0], its high word sign-extended to HI.d[0]; lane 2 likewise to rd.d[1], LO.d[1],
//   HI.d[1]. The accumulator of PMADDW/PMSUBW is HI.w[0]:LO.w[0] for lane 0 and HI.w[2]:LO.w[2]
//   for lane 2 (the low words of each 64-bit HI/LO lane), the same reading as madd32.
//   PMULTH / PMADDH / PMSUBH: eight halfword products p[i] = rs.h[i] * rt.h[i] (signed, 32-bit)
//   land in LO.w = {p0, p1, p4, p5}, HI.w = {p2, p3, p6, p7}; rd.w = {p0, p2, p4, p6}. The
//   accumulating forms add to / subtract from the LO/HI lane that receives the product.
//   PHMADH: s[i] = p[2i+1] + p[2i]; PHMSBH: s[i] = p[2i+1] - p[2i]. rd.w = {s0, s1, s2, s3};
//   LO.w = {s0, o0, s2, o2}, HI.w = {s1, o1, s3, o3} where o[i] = p[2i+1] (PHMADH) or
//   ~p[2i+1] (PHMSBH). All of HI and LO is written.
//   PMULTUW / PMADDUW: unsigned products, but like MULTU the 32-bit halves are sign-extended
//   into the 64-bit LO/HI lanes.
//   PDIVW / PDIVUW: lanes 0 and 2, quotient sign-extended to LO.d[k], remainder to HI.d[k] with
//   exactly the div32 / divu32 conventions: divide by zero gives quotient -1 (dividend >= 0) or
//   +1 (dividend < 0; PDIVUW always 0xFFFFFFFF) and remainder = dividend; INT_MIN / -1 gives
//   quotient INT_MIN, remainder 0. (The hardware rows of muldiv.expected show the same values.)
//   PDIVBW: every word of rs divided by the low halfword of rt (sign-extended); the four
//   quotients fill LO.w[0..3], the four remainders HI.w[0..3] (not sign-extended: each is one
//   word lane), again with div32's conventions.
//   PLZCW: two word results in rd.d[0]; rd.d[1] is left unchanged (hardware).
//   Packed shifts: PSLLH/PSRLH/PSRAH use sa & 15, PSLLW/PSRLW/PSRAW sa & 31, PSLLVW/PSRLVW/
//   PSRAVW the low 5 bits of rs.w[0] / rs.w[2].

// --------------------------------------------------------------------------- lane helpers
constexpr s32 sat_s32(s64 v) {
    return v > static_cast<s64>(INT32_MAX) ? INT32_MAX : v < static_cast<s64>(INT32_MIN) ? INT32_MIN : static_cast<s32>(v);
}
constexpr s16 sat_s16(s32 v) { return v > 32767 ? static_cast<s16>(32767) : v < -32768 ? static_cast<s16>(-32768) : static_cast<s16>(v); }
constexpr s8 sat_s8(s32 v) { return v > 127 ? static_cast<s8>(127) : v < -128 ? static_cast<s8>(-128) : static_cast<s8>(v); }
constexpr u32 sat_u32(u64 v) { return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<u32>(v); }
constexpr u16 sat_u16(u32 v) { return v > 0xFFFFu ? static_cast<u16>(0xFFFF) : static_cast<u16>(v); }
constexpr u8 sat_u8(u32 v) { return v > 0xFFu ? static_cast<u8>(0xFF) : static_cast<u8>(v); }

/// u128 from two doublewords (d[0] = low).
inline u128 make128(u64 lo, u64 hi) {
    u128 r{};
    r.d[0] = lo;
    r.d[1] = hi;
    return r;
}

/// The two 128-bit HI/LO results of a parallel divide or a PMTHL.
struct HiLo128 {
    u128 lo;
    u128 hi;
};
/// HI/LO plus the rd value of the parallel multiply family.
struct MulHiLo128 {
    u128 lo;
    u128 hi;
    u128 rd;
};

// ------------------------------------------------------------------------------------ MMI0
inline u128 paddw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = a.w[i] + b.w[i];
    return r;
}
inline u128 psubw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = a.w[i] - b.w[i];
    return r;
}
/// PCGT*: signed greater-than per lane, all ones when true, all zeros otherwise.
inline u128 pcgtw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = static_cast<s32>(a.w[i]) > static_cast<s32>(b.w[i]) ? 0xFFFFFFFFu : 0u;
    return r;
}
inline u128 pmaxw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = static_cast<s32>(a.w[i]) > static_cast<s32>(b.w[i]) ? a.w[i] : b.w[i];
    return r;
}
inline u128 paddh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<u16>(a.h[i] + b.h[i]);
    return r;
}
inline u128 psubh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<u16>(a.h[i] - b.h[i]);
    return r;
}
inline u128 pcgth(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<s16>(a.h[i]) > static_cast<s16>(b.h[i]) ? 0xFFFFu : 0u;
    return r;
}
inline u128 pmaxh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<s16>(a.h[i]) > static_cast<s16>(b.h[i]) ? a.h[i] : b.h[i];
    return r;
}
inline u128 paddb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) r.b[i] = static_cast<u8>(a.b[i] + b.b[i]);
    return r;
}
inline u128 psubb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) r.b[i] = static_cast<u8>(a.b[i] - b.b[i]);
    return r;
}
inline u128 pcgtb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) r.b[i] = static_cast<s8>(a.b[i]) > static_cast<s8>(b.b[i]) ? 0xFFu : 0u;
    return r;
}
/// Signed saturating add/sub: words clamp to [INT32_MIN, INT32_MAX], halfwords to
/// [-32768, 32767], bytes to [-128, 127].
inline u128 paddsw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.w[i] = static_cast<u32>(sat_s32(static_cast<s64>(static_cast<s32>(a.w[i])) + static_cast<s64>(static_cast<s32>(b.w[i]))));
    }
    return r;
}
inline u128 psubsw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.w[i] = static_cast<u32>(sat_s32(static_cast<s64>(static_cast<s32>(a.w[i])) - static_cast<s64>(static_cast<s32>(b.w[i]))));
    }
    return r;
}
inline u128 pextlw(u128 a, u128 b) {
    u128 r{};
    r.w[0] = b.w[0];
    r.w[1] = a.w[0];
    r.w[2] = b.w[1];
    r.w[3] = a.w[1];
    return r;
}
inline u128 ppacw(u128 a, u128 b) {
    u128 r{};
    r.w[0] = b.w[0];
    r.w[1] = b.w[2];
    r.w[2] = a.w[0];
    r.w[3] = a.w[2];
    return r;
}
inline u128 paddsh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) {
        r.h[i] = static_cast<u16>(sat_s16(static_cast<s32>(static_cast<s16>(a.h[i])) + static_cast<s32>(static_cast<s16>(b.h[i]))));
    }
    return r;
}
inline u128 psubsh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) {
        r.h[i] = static_cast<u16>(sat_s16(static_cast<s32>(static_cast<s16>(a.h[i])) - static_cast<s32>(static_cast<s16>(b.h[i]))));
    }
    return r;
}
inline u128 pextlh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.h[2 * i] = b.h[i];
        r.h[2 * i + 1] = a.h[i];
    }
    return r;
}
inline u128 ppach(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.h[i] = b.h[2 * i];
        r.h[4 + i] = a.h[2 * i];
    }
    return r;
}
inline u128 paddsb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) {
        r.b[i] = static_cast<u8>(sat_s8(static_cast<s32>(static_cast<s8>(a.b[i])) + static_cast<s32>(static_cast<s8>(b.b[i]))));
    }
    return r;
}
inline u128 psubsb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) {
        r.b[i] = static_cast<u8>(sat_s8(static_cast<s32>(static_cast<s8>(a.b[i])) - static_cast<s32>(static_cast<s8>(b.b[i]))));
    }
    return r;
}
inline u128 pextlb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) {
        r.b[2 * i] = b.b[i];
        r.b[2 * i + 1] = a.b[i];
    }
    return r;
}
inline u128 ppacb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) {
        r.b[i] = b.b[2 * i];
        r.b[8 + i] = a.b[2 * i];
    }
    return r;
}
/// PEXT5: each word's low 16 bits, a 1:5:5:5 a:b:g:r pixel, becomes 32-bit a:b:g:r with each
/// 5-bit field in the top of its byte (low bits zero); the upper 16 source bits are ignored.
inline u128 pext5(u128 t) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        const u32 v = t.w[i] & 0xFFFFu;
        r.w[i] = ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19) | (((v >> 15) & 1u) << 31);
    }
    return r;
}
/// PPAC5: the inverse of PEXT5 (top 5 bits of each byte, bit 31 as alpha); upper 16 bits 0.
inline u128 ppac5(u128 t) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        const u32 v = t.w[i];
        r.w[i] = ((v >> 3) & 0x1Fu) | (((v >> 11) & 0x1Fu) << 5) | (((v >> 19) & 0x1Fu) << 10) | (((v >> 31) & 1u) << 15);
    }
    return r;
}

// ------------------------------------------------------------------------------------ MMI1
/// PABS*: absolute value per lane; the most negative value saturates to the most positive.
inline u128 pabsw(u128 t) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        const s32 v = static_cast<s32>(t.w[i]);
        r.w[i] = v == INT32_MIN ? 0x7FFFFFFFu : static_cast<u32>(v < 0 ? -v : v);
    }
    return r;
}
inline u128 pabsh(u128 t) {
    u128 r{};
    for (int i = 0; i < 8; ++i) {
        const s32 v = static_cast<s16>(t.h[i]);
        r.h[i] = v == -32768 ? 0x7FFFu : static_cast<u16>(v < 0 ? -v : v);
    }
    return r;
}
inline u128 pceqw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = a.w[i] == b.w[i] ? 0xFFFFFFFFu : 0u;
    return r;
}
inline u128 pminw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = static_cast<s32>(a.w[i]) < static_cast<s32>(b.w[i]) ? a.w[i] : b.w[i];
    return r;
}
/// PADSBH: the low four halfwords are rs - rt, the high four rs + rt (wrapping).
inline u128 padsbh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.h[i] = static_cast<u16>(a.h[i] - b.h[i]);
    for (int i = 4; i < 8; ++i) r.h[i] = static_cast<u16>(a.h[i] + b.h[i]);
    return r;
}
inline u128 pceqh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = a.h[i] == b.h[i] ? 0xFFFFu : 0u;
    return r;
}
inline u128 pminh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<s16>(a.h[i]) < static_cast<s16>(b.h[i]) ? a.h[i] : b.h[i];
    return r;
}
inline u128 pceqb(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) r.b[i] = a.b[i] == b.b[i] ? 0xFFu : 0u;
    return r;
}
/// Unsigned saturating add/sub: adds clamp to the lane's all-ones, subs clamp at 0.
inline u128 padduw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = sat_u32(static_cast<u64>(a.w[i]) + static_cast<u64>(b.w[i]));
    return r;
}
inline u128 psubuw(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = a.w[i] < b.w[i] ? 0u : a.w[i] - b.w[i];
    return r;
}
inline u128 pextuw(u128 a, u128 b) {
    u128 r{};
    r.w[0] = b.w[2];
    r.w[1] = a.w[2];
    r.w[2] = b.w[3];
    r.w[3] = a.w[3];
    return r;
}
inline u128 padduh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = sat_u16(static_cast<u32>(a.h[i]) + static_cast<u32>(b.h[i]));
    return r;
}
inline u128 psubuh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = a.h[i] < b.h[i] ? 0u : static_cast<u16>(a.h[i] - b.h[i]);
    return r;
}
inline u128 pextuh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.h[2 * i] = b.h[4 + i];
        r.h[2 * i + 1] = a.h[4 + i];
    }
    return r;
}
inline u128 paddub(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) r.b[i] = sat_u8(static_cast<u32>(a.b[i]) + static_cast<u32>(b.b[i]));
    return r;
}
inline u128 psubub(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 16; ++i) r.b[i] = a.b[i] < b.b[i] ? 0u : static_cast<u8>(a.b[i] - b.b[i]);
    return r;
}
inline u128 pextub(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 8; ++i) {
        r.b[2 * i] = b.b[8 + i];
        r.b[2 * i + 1] = a.b[8 + i];
    }
    return r;
}
/// QFSRV: the 256-bit value rs:rt (rs the upper 128 bits, rt the lower) shifted right by SA
/// *bytes*; the low 128 bits go to rd. SA is a byte count 0..15 (the "SA register" section).
inline u128 qfsrv(u128 a, u128 b, u32 sa) {
    u8 buf[32];
    for (int i = 0; i < 16; ++i) {
        buf[i] = b.b[i];
        buf[16 + i] = a.b[i];
    }
    const u32 shift = sa & 15u;
    u128 r{};
    for (u32 i = 0; i < 16; ++i) r.b[i] = buf[i + shift];
    return r;
}

// ------------------------------------------------------------------------------------ MMI2
/// Placement shared by the parallel word multiplies: 64-bit results p0 (lane 0) and p2 (lane 2)
/// -> rd.d[k] = p, LO.d[k] = sext32(low word), HI.d[k] = sext32(high word).
inline MulHiLo128 place_pmulw(u64 p0, u64 p2) {
    MulHiLo128 m{};
    m.rd = make128(p0, p2);
    m.lo = make128(sext32(lo32(p0)), sext32(lo32(p2)));
    m.hi = make128(sext32(hi32(p0)), sext32(hi32(p2)));
    return m;
}
/// The accumulator of PMADDW/PMSUBW for word lane `w` (0 or 2): HI.w[w]:LO.w[w].
inline u64 pacc_w(u128 hi, u128 lo, int w) { return (static_cast<u64>(hi.w[w]) << 32) | lo.w[w]; }
inline u64 smul32(u32 a, u32 b) {
    return static_cast<u64>(static_cast<s64>(static_cast<s32>(a)) * static_cast<s64>(static_cast<s32>(b)));
}
inline u64 umul32(u32 a, u32 b) { return static_cast<u64>(a) * static_cast<u64>(b); }

/// PMULTW: signed word lanes 0 and 2 of rs * rt (see the HI/LO layout above).
inline MulHiLo128 pmultw(u128 a, u128 b) { return place_pmulw(smul32(a.w[0], b.w[0]), smul32(a.w[2], b.w[2])); }
/// PMADDW: (HI.w[k]:LO.w[k]) + rs.w[k] * rt.w[k] for k = 0, 2.
inline MulHiLo128 pmaddw(u128 hi, u128 lo, u128 a, u128 b) {
    return place_pmulw(pacc_w(hi, lo, 0) + smul32(a.w[0], b.w[0]), pacc_w(hi, lo, 2) + smul32(a.w[2], b.w[2]));
}
/// PMSUBW: (HI.w[k]:LO.w[k]) - rs.w[k] * rt.w[k].
inline MulHiLo128 pmsubw(u128 hi, u128 lo, u128 a, u128 b) {
    return place_pmulw(pacc_w(hi, lo, 0) - smul32(a.w[0], b.w[0]), pacc_w(hi, lo, 2) - smul32(a.w[2], b.w[2]));
}
/// PMULTUW / PMADDUW: unsigned products, same placement.
inline MulHiLo128 pmultuw(u128 a, u128 b) { return place_pmulw(umul32(a.w[0], b.w[0]), umul32(a.w[2], b.w[2])); }
inline MulHiLo128 pmadduw(u128 hi, u128 lo, u128 a, u128 b) {
    return place_pmulw(pacc_w(hi, lo, 0) + umul32(a.w[0], b.w[0]), pacc_w(hi, lo, 2) + umul32(a.w[2], b.w[2]));
}
/// PDIVW: signed word lanes 0 and 2, quotient -> LO.d[k], remainder -> HI.d[k] (div32 rules).
inline HiLo128 pdivw(u128 a, u128 b) {
    const MulDiv q0 = div32(a.w[0], b.w[0]);
    const MulDiv q2 = div32(a.w[2], b.w[2]);
    return HiLo128{make128(q0.lo, q2.lo), make128(q0.hi, q2.hi)};
}
/// PDIVUW: unsigned, divu32 rules.
inline HiLo128 pdivuw(u128 a, u128 b) {
    const MulDiv q0 = divu32(a.w[0], b.w[0]);
    const MulDiv q2 = divu32(a.w[2], b.w[2]);
    return HiLo128{make128(q0.lo, q2.lo), make128(q0.hi, q2.hi)};
}
/// PDIVBW: every word of rs / sext16(rt.h[0]); quotients -> LO.w[i], remainders -> HI.w[i].
inline HiLo128 pdivbw(u128 a, u128 b) {
    const u32 divisor = static_cast<u32>(static_cast<s32>(static_cast<s16>(b.h[0])));
    HiLo128 r{};
    for (int i = 0; i < 4; ++i) {
        const MulDiv q = div32(a.w[i], divisor);
        r.lo.w[i] = lo32(q.lo);
        r.hi.w[i] = lo32(q.hi);
    }
    return r;
}
/// The eight signed halfword products of the PMULTH family.
inline void pmulh_products(u128 a, u128 b, u32 (&p)[8]) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<u32>(static_cast<s32>(static_cast<s16>(a.h[i])) * static_cast<s32>(static_cast<s16>(b.h[i])));
    }
}
/// LO.w = {p0, p1, p4, p5}, HI.w = {p2, p3, p6, p7}, rd.w = {p0, p2, p4, p6}.
inline MulHiLo128 place_pmulh(const u32 (&p)[8]) {
    MulHiLo128 m{};
    m.lo.w[0] = p[0];
    m.lo.w[1] = p[1];
    m.hi.w[0] = p[2];
    m.hi.w[1] = p[3];
    m.lo.w[2] = p[4];
    m.lo.w[3] = p[5];
    m.hi.w[2] = p[6];
    m.hi.w[3] = p[7];
    m.rd.w[0] = p[0];
    m.rd.w[1] = p[2];
    m.rd.w[2] = p[4];
    m.rd.w[3] = p[6];
    return m;
}
/// The LO/HI lane that product i lands in, read back as the accumulator of PMADDH/PMSUBH.
inline u32 pacc_h(u128 hi, u128 lo, int i) {
    static constexpr int kLane[8] = {0, 1, 0, 1, 2, 3, 2, 3};
    const bool in_hi = (i & 2) != 0;
    return in_hi ? hi.w[kLane[i]] : lo.w[kLane[i]];
}
inline MulHiLo128 pmulth(u128 a, u128 b) {
    u32 p[8];
    pmulh_products(a, b, p);
    return place_pmulh(p);
}
inline MulHiLo128 pmaddh(u128 hi, u128 lo, u128 a, u128 b) {
    u32 p[8];
    pmulh_products(a, b, p);
    for (int i = 0; i < 8; ++i) p[i] = pacc_h(hi, lo, i) + p[i];
    return place_pmulh(p);
}
inline MulHiLo128 pmsubh(u128 hi, u128 lo, u128 a, u128 b) {
    u32 p[8];
    pmulh_products(a, b, p);
    for (int i = 0; i < 8; ++i) p[i] = pacc_h(hi, lo, i) - p[i];
    return place_pmulh(p);
}
/// PHMADH / PHMSBH placement: s[i] (the pair result) and o[i] (the odd-lane side value) ->
/// rd.w = {s0, s1, s2, s3}; LO.w = {s0, o0, s2, o2}; HI.w = {s1, o1, s3, o3}. Every lane of HI
/// and LO is written (ps2autotests cpu/ee_simd/muldiv.expected, recorded on hardware).
inline MulHiLo128 place_phmad(const u32 (&s)[4], const u32 (&o)[4]) {
    MulHiLo128 m{};
    m.lo.w[0] = s[0];
    m.lo.w[1] = o[0];
    m.hi.w[0] = s[1];
    m.hi.w[1] = o[1];
    m.lo.w[2] = s[2];
    m.lo.w[3] = o[2];
    m.hi.w[2] = s[3];
    m.hi.w[3] = o[3];
    for (int i = 0; i < 4; ++i) m.rd.w[i] = s[i];
    return m;
}
/// PHMADH: s[i] = p[2i+1] + p[2i]; the odd word lanes of LO/HI receive p[2i+1].
inline MulHiLo128 phmadh(u128 a, u128 b) {
    u32 p[8];
    pmulh_products(a, b, p);
    const u32 s[4] = {p[1] + p[0], p[3] + p[2], p[5] + p[4], p[7] + p[6]};
    const u32 o[4] = {p[1], p[3], p[5], p[7]};
    return place_phmad(s, o);
}
/// PHMSBH: s[i] = p[2i+1] - p[2i] (odd-lane product minus even-lane product); the odd word
/// lanes of LO/HI receive ~p[2i+1] (the one's complement, exactly as hardware reports it).
inline MulHiLo128 phmsbh(u128 a, u128 b) {
    u32 p[8];
    pmulh_products(a, b, p);
    const u32 s[4] = {p[1] - p[0], p[3] - p[2], p[5] - p[4], p[7] - p[6]};
    const u32 o[4] = {~p[1], ~p[3], ~p[5], ~p[7]};
    return place_phmad(s, o);
}
/// PSLLVW/PSRLVW/PSRAVW: word lanes 0 and 2 of rt shifted by the low 5 bits of the same lane
/// of rs, each 32-bit result sign-extended into rd.d[0] / rd.d[1].
inline u128 psllvw(u128 t, u128 s) { return make128(sll32(t.w[0], s.w[0]), sll32(t.w[2], s.w[2])); }
inline u128 psrlvw(u128 t, u128 s) { return make128(srl32(t.w[0], s.w[0]), srl32(t.w[2], s.w[2])); }
inline u128 psravw(u128 t, u128 s) { return make128(sra32(t.w[0], s.w[0]), sra32(t.w[2], s.w[2])); }
inline u128 pinth(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.h[2 * i] = b.h[i];
        r.h[2 * i + 1] = a.h[4 + i];
    }
    return r;
}
inline u128 pinteh(u128 a, u128 b) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.h[2 * i] = b.h[2 * i];
        r.h[2 * i + 1] = a.h[2 * i];
    }
    return r;
}
inline u128 pcpyld(u128 a, u128 b) { return make128(b.d[0], a.d[0]); }
inline u128 pcpyud(u128 a, u128 b) { return make128(a.d[1], b.d[1]); }
inline u128 pand(u128 a, u128 b) { return make128(a.d[0] & b.d[0], a.d[1] & b.d[1]); }
inline u128 pxor(u128 a, u128 b) { return make128(a.d[0] ^ b.d[0], a.d[1] ^ b.d[1]); }
inline u128 por(u128 a, u128 b) { return make128(a.d[0] | b.d[0], a.d[1] | b.d[1]); }
inline u128 pnor(u128 a, u128 b) { return make128(~(a.d[0] | b.d[0]), ~(a.d[1] | b.d[1])); }
inline u128 pexeh(u128 t) {
    u128 r{};
    for (int half = 0; half < 8; half += 4) {
        r.h[half + 0] = t.h[half + 2];
        r.h[half + 1] = t.h[half + 1];
        r.h[half + 2] = t.h[half + 0];
        r.h[half + 3] = t.h[half + 3];
    }
    return r;
}
inline u128 pexch(u128 t) {
    u128 r{};
    for (int half = 0; half < 8; half += 4) {
        r.h[half + 0] = t.h[half + 0];
        r.h[half + 1] = t.h[half + 2];
        r.h[half + 2] = t.h[half + 1];
        r.h[half + 3] = t.h[half + 3];
    }
    return r;
}
inline u128 prevh(u128 t) {
    u128 r{};
    for (int half = 0; half < 8; half += 4) {
        for (int i = 0; i < 4; ++i) r.h[half + i] = t.h[half + 3 - i];
    }
    return r;
}
inline u128 pexew(u128 t) {
    u128 r{};
    r.w[0] = t.w[2];
    r.w[1] = t.w[1];
    r.w[2] = t.w[0];
    r.w[3] = t.w[3];
    return r;
}
inline u128 pexcw(u128 t) {
    u128 r{};
    r.w[0] = t.w[0];
    r.w[1] = t.w[2];
    r.w[2] = t.w[1];
    r.w[3] = t.w[3];
    return r;
}
inline u128 prot3w(u128 t) {
    u128 r{};
    r.w[0] = t.w[1];
    r.w[1] = t.w[2];
    r.w[2] = t.w[0];
    r.w[3] = t.w[3];
    return r;
}
inline u128 pcpyh(u128 t) {
    u128 r{};
    for (int i = 0; i < 4; ++i) {
        r.h[i] = t.h[0];
        r.h[4 + i] = t.h[4];
    }
    return r;
}

// -------------------------------------------------------------------- MMI top level (funct)
/// PLZCW: for each of the two words of rs.d[0], the number of leading bits equal to the sign
/// bit, minus one (0 -> 31, -1 -> 31, 1 -> 30, 0x80000000 -> 0, 0x40000000 -> 0). Returns the
/// two counts packed as rd.d[0]; the upper 64 bits of rd are not written (hardware-checked).
constexpr u32 plzc32(u32 v) {
    const u32 x = (v & 0x80000000u) ? ~v : v;
    u32 n = 0;
    for (u32 bit = 0x80000000u; bit != 0 && (x & bit) == 0; bit >>= 1) ++n;
    return n - 1u;  // x has bit 31 clear by construction, so n >= 1
}
constexpr u64 plzcw(u64 v) { return (static_cast<u64>(plzc32(hi32(v))) << 32) | plzc32(lo32(v)); }

inline u128 pmfhl_lw(u128 hi, u128 lo) {
    u128 r{};
    r.w[0] = lo.w[0];
    r.w[1] = hi.w[0];
    r.w[2] = lo.w[2];
    r.w[3] = hi.w[2];
    return r;
}
inline u128 pmfhl_uw(u128 hi, u128 lo) {
    u128 r{};
    r.w[0] = lo.w[1];
    r.w[1] = hi.w[1];
    r.w[2] = lo.w[3];
    r.w[3] = hi.w[3];
    return r;
}
/// PMFHL.SLW: HI.w[k]:LO.w[k] (k = 0, 2) saturated to signed 32 bits, sign-extended to 64.
inline u128 pmfhl_slw(u128 hi, u128 lo) {
    const s64 v0 = static_cast<s64>(pacc_w(hi, lo, 0));
    const s64 v2 = static_cast<s64>(pacc_w(hi, lo, 2));
    return make128(sext32(static_cast<u32>(sat_s32(v0))), sext32(static_cast<u32>(sat_s32(v2))));
}
inline u128 pmfhl_lh(u128 hi, u128 lo) {
    u128 r{};
    r.h[0] = lo.h[0];
    r.h[1] = lo.h[2];
    r.h[2] = hi.h[0];
    r.h[3] = hi.h[2];
    r.h[4] = lo.h[4];
    r.h[5] = lo.h[6];
    r.h[6] = hi.h[4];
    r.h[7] = hi.h[6];
    return r;
}
inline u128 pmfhl_sh(u128 hi, u128 lo) {
    u128 r{};
    r.h[0] = static_cast<u16>(sat_s16(static_cast<s32>(lo.w[0])));
    r.h[1] = static_cast<u16>(sat_s16(static_cast<s32>(lo.w[1])));
    r.h[2] = static_cast<u16>(sat_s16(static_cast<s32>(hi.w[0])));
    r.h[3] = static_cast<u16>(sat_s16(static_cast<s32>(hi.w[1])));
    r.h[4] = static_cast<u16>(sat_s16(static_cast<s32>(lo.w[2])));
    r.h[5] = static_cast<u16>(sat_s16(static_cast<s32>(lo.w[3])));
    r.h[6] = static_cast<u16>(sat_s16(static_cast<s32>(hi.w[2])));
    r.h[7] = static_cast<u16>(sat_s16(static_cast<s32>(hi.w[3])));
    return r;
}
/// PMTHL.LW: LO.w[0] = rs.w[0], HI.w[0] = rs.w[1], LO.w[2] = rs.w[2], HI.w[2] = rs.w[3]; the
/// other lanes of HI and LO are preserved.
inline HiLo128 pmthl_lw(u128 hi, u128 lo, u128 s) {
    HiLo128 r{lo, hi};
    r.lo.w[0] = s.w[0];
    r.hi.w[0] = s.w[1];
    r.lo.w[2] = s.w[2];
    r.hi.w[2] = s.w[3];
    return r;
}
/// Packed immediate shifts: every lane independently; the amount is masked to 4 bits for
/// halfwords and 5 bits for words (the sa field is 5 bits wide).
inline u128 psllh(u128 t, u32 sa) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<u16>(t.h[i] << (sa & 15u));
    return r;
}
inline u128 psrlh(u128 t, u32 sa) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<u16>(t.h[i] >> (sa & 15u));
    return r;
}
inline u128 psrah(u128 t, u32 sa) {
    u128 r{};
    for (int i = 0; i < 8; ++i) r.h[i] = static_cast<u16>(static_cast<s16>(t.h[i]) >> (sa & 15u));
    return r;
}
inline u128 psllw(u128 t, u32 sa) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = t.w[i] << (sa & 31u);
    return r;
}
inline u128 psrlw(u128 t, u32 sa) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = t.w[i] >> (sa & 31u);
    return r;
}
inline u128 psraw(u128 t, u32 sa) {
    u128 r{};
    for (int i = 0; i < 4; ++i) r.w[i] = static_cast<u32>(static_cast<s32>(t.w[i]) >> (sa & 31u));
    return r;
}

// -------------------------------------------------------------------------------- control flow
/// Link value of JAL/JALR/BxxAL: the address after the delay slot, as the 64-bit PC (a KSEG0
/// pc such as 0x80001000 links 0xFFFFFFFF80001008, so 64-bit compares against `lui`-built
/// addresses agree with hardware).
constexpr u64 link_address(u32 pc) { return sext32(pc + 8u); }

// -------------------------------------------------------------------------------------- COP0
// Status bits (ps2tek "COP0 Status register") the M0 model touches: EI/DI flip EIE, ERET clears
// EXL.
inline constexpr u32 kCop0StatusExl = 1u << 1;
inline constexpr u32 kCop0StatusEie = 1u << 16;

}  // namespace ps2::ops
