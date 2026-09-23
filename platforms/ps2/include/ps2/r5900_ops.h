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
// bits. The COP1 section (M1.5) wraps ps2/ps2float.h and owns the FCR0/FCR31 model; its FCR31
// operand is passed by reference so interpreter and emitted code update Ctx::fcr31 identically.
// The COP2 section (M1.7) does the same for VU0 macro mode over u128 registers and Ctx::vi.
// The COP0 section (M1.6) is the one exception to "no Ctx": Count and the performance counters
// are functions of the cycle clock, so cop0_mfc0/cop0_mtc0 take the Ctx. The interpreter and
// emitted code both call exactly these two functions for every modelled COP0 register.
#pragma once
#include "common/types.h"
#include "ps2/ps2float.h"
#include "recomp/ctx.h"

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
/// The MADD accumulator input read from a HI or LO register: the low word of lane `lane`
/// (0 = classic HI/LO in d[0], 1 = HI1/LO1 in d[1]), i.e. w[2 * lane]. The interpreter and
/// the emitted code both read the madd32/maddu32 `hi` / `lo` operands through this one helper.
constexpr u32 madd_acc_word(const u128& r, int lane) { return r.w[2 * lane]; }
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
/// LWR as the full 64-bit register result, `old` = rt's low doubleword. When the load reaches
/// bit 31 (b = 0, the whole word) the word is sign-extended like LW; otherwise bits 63..32 of rt
/// are kept unchanged. Real-hardware rows (ps2autotests cpu/ee/lsu.expected, rt printed as
/// w3 w2 w1 w0 before/after):
///   L72 `lwr +0`, rt = ffffffff_abcd4321   -> 00000000 23456789  (b = 0: sign-extended)
///   L77 `lwr +0`, rt = 00001338_00001337   -> 00000000 23456789  (b = 0: sign-extended)
///   L79 `lwr +1`, rt = 00001338_00001337   -> 00001338 00234567  (b = 1: upper word kept)
///   L74 `lwr +1`, rt = ffffffff_abcd4321   -> ffffffff ab234567  (b = 1: upper word kept)
///   L80 `lwl +0/lwr +3` -> ffffffff 89001323 (lwr +3 keeps the upper word lwl produced)
/// LWL always writes bit 31, so it is always sign-extended (L71, L76, L78): sext32(lwl_merge).
constexpr u64 lwr_load(u32 word, u32 b, u64 old) {
    const u32 m = lwr_merge(word, b, static_cast<u32>(old));
    return (b & 3u) == 0 ? sext32(m) : (old & 0xFFFFFFFF00000000ull) | m;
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
// Status bits (ps2tek "COP0 Status register"): EI/DI flip EIE, ERET clears EXL; ERL and KSU
// (bits 4..3: 0 kernel, 1 supervisor, 2 user) select the mode the performance counters filter on.
inline constexpr u32 kCop0StatusExl = 1u << 1;
inline constexpr u32 kCop0StatusErl = 1u << 2;
inline constexpr u32 kCop0StatusEie = 1u << 16;
/// Cause bit 15: COP0 timer interrupt pending (ps2tek "COP0 Cause register").
inline constexpr u32 kCop0CauseTimer = 1u << 15;

// COP0 register numbers (ps2tek "COP0 registers").
enum Cop0Reg : u32 {
    kC0Index = 0, kC0Random = 1, kC0EntryLo0 = 2, kC0EntryLo1 = 3, kC0Context = 4, kC0PageMask = 5,
    kC0Wired = 6, kC0BadVAddr = 8, kC0Count = 9, kC0EntryHi = 10, kC0Compare = 11, kC0Status = 12,
    kC0Cause = 13, kC0Epc = 14, kC0PRId = 15, kC0Config = 16, kC0BadPAddr = 23, kC0Debug = 24,
    kC0Perf = 25, kC0TagLo = 28, kC0TagHi = 29, kC0ErrorEpc = 30,
};

/// True for the COP0 registers the model implements (M1.6). The rest are the reserved numbers
/// 7, 17-22, 26, 27, 31 and PRId (15), whose value no allowed source states. They read 0 and
/// ignore writes in the interpreter, which logs them once; the emitter hands them over so that
/// log stays in one place.
constexpr bool cop0_modelled(u32 reg) {
    switch (reg & 31u) {
    case 7: case 15: case 17: case 18: case 19: case 20: case 21: case 22: case 26: case 27: case 31:
        return false;
    default:
        return true;
    }
}

// Performance counters (COP0 register 25). Instruction encoding (MFC0/MTC0 with rd = 25, as in
// the upstream ee_cop0/performance.elf): bit 0 = 1 selects a counter (MFPC/MTPC), bit 0 = 0 the
// control register PCCR (MFPS/MTPS); bits 5..1 are the index. PCCR layout (the driver's
// RegPCCR enum): EXL0/K0/S0/U0 = bits 1-4, EVENT0 = bits 9..5, EXL1/K1/S1/U1 = bits 11-14,
// EVENT1 = bits 19..15, CTE (count enable) = bit 31. Real-hardware rows,
// ps2autotests cpu/ee_cop0/performance.expected:
//   L2/L3  MTPC 0x89ABCDEF / 0x01234567 read back unchanged: both counters hold 32 bits.
//   L4     MTPS 0x7FFFFFFF reads back 0x000FFBFE: writable = bits 1-9 and 11-19 (plus CTE,
//          bit 31, which that row does not exercise; the driver's own enable sets it).
//   L5/L6  any even index reads/writes PCR0, any odd index PCR1.
//   L7/L8  MFPS of any index reads PCCR; MTPS of an index other than 0 is ignored.
//   L9-L12 with CTE set and event 1 ("processor cycle") a counter advances only when one of its
//          four mode bits matches the current mode; event 0 or no mode bits: it stays.
// Only event 1 (processor cycles) is modelled; the other events never advance a counter (no
// recording exercises them). Counting is by Ctx::cycles (the model's EE cycle clock). The counter
// overflow flag / exception is not modelled; counters wrap at 32 bits.
inline constexpr u32 kPccrWritable = 0x800FFBFEu;
inline constexpr u32 kPccrCte = 1u << 31;
inline constexpr u32 kPerfEventCycles = 1u;

/// The PCCR mode bit (as for counter 0: bit 1 EXL, 2 K, 3 S, 4 U) matching Status, or 0 for the
/// undefined KSU = 3.
constexpr u32 perf_mode_bit(u32 status) {
    if (status & (kCop0StatusExl | kCop0StatusErl)) return 1u << 1;
    switch ((status >> 3) & 3u) {
    case 0: return 1u << 2;
    case 1: return 1u << 3;
    case 2: return 1u << 4;
    default: return 0;
    }
}
/// True when counter `n` (0 or 1) advances under `pccr` in the mode `status` selects.
constexpr bool perf_counts(u32 pccr, u32 n, u32 status) {
    if (!(pccr & kPccrCte)) return false;
    const u32 shift = n ? 10u : 0u;
    if (((pccr >> (5u + shift)) & 31u) != kPerfEventCycles) return false;
    return (pccr & (perf_mode_bit(status) << shift)) != 0;
}

/// The EE cycle count "now" for a COP0 access. Interpreted code has already added the accessing
/// instruction's cycles to ctx->cycles; translated code adds its block's cycles only at the
/// block end, so the emitter passes the cycles of the block executed so far (this instruction
/// included) as `pending`. Both modes therefore see the same clock value.
inline u64 cop0_now(const recomp::rt::Ctx* ctx, u32 pending) { return ctx->cycles + pending; }

/// Count (ps2tek: increments every EE cycle). Count == Compare does not raise the timer
/// interrupt yet (M2, together with INTC/timers; STATUS "M2 note").
inline u32 cop0_count(const recomp::rt::Ctx* ctx, u64 now) {
    return ctx->cop0_count_bias + static_cast<u32>(now);
}

/// Brings the performance counters up to `now` under the current PCCR and Status. Called before
/// every read or write of register 25 and before every MTC0 Status (the mode filter), so the
/// only approximation is that a Status change made elsewhere (ERET, the kernel HLE) takes
/// effect at the next such access.
inline void cop0_perf_sync(recomp::rt::Ctx* ctx, u64 now) {
    const u32 delta = static_cast<u32>(now - ctx->cop0_perf_sync);
    ctx->cop0_perf_sync = now;
    if (perf_counts(ctx->cop0_pccr, 0, ctx->cop0_status)) ctx->cop0_pcr0 += delta;
    if (perf_counts(ctx->cop0_pccr, 1, ctx->cop0_status)) ctx->cop0_pcr1 += delta;
}

/// EI: sets Status.EIE. A pending interrupt may now be deliverable, so the next safe point
/// re-examines it (next_event = 0; M2.2, ps2/events.h). DI only clears EIE (inline in both
/// modes): nothing becomes deliverable by it.
inline void cop0_ei(recomp::rt::Ctx* ctx) {
    ctx->cop0_status |= kCop0StatusEie;
    ctx->next_event = 0;
}

/// MFC0 (incl. MFPS/MFPC) of the instruction `word`; the caller sign-extends into rt.
/// Unmodelled registers (cop0_modelled false) read 0.
inline u32 cop0_mfc0(recomp::rt::Ctx* ctx, u32 word, u32 pending) {
    const u32 reg = (word >> 11) & 31u;
    const u64 now = cop0_now(ctx, pending);
    switch (reg) {
    case kC0Count:
        return cop0_count(ctx, now);
    case kC0Status:
        return ctx->cop0_status;
    case kC0Cause:
        return ctx->cop0_cause;
    case kC0Epc:
        return ctx->cop0_epc;
    case kC0Perf:
        cop0_perf_sync(ctx, now);
        if (!(word & 1u)) return ctx->cop0_pccr;               // MFPS, any index
        return (word & 2u) ? ctx->cop0_pcr1 : ctx->cop0_pcr0;  // MFPC: index parity
    default:
        return cop0_modelled(reg) ? ctx->cop0_regs[reg] : 0u;
    }
}

/// MTC0 (incl. MTPS/MTPC) of the instruction `word` with the low 32 bits of rt.
/// BadVAddr is read-only (MIPS: written by exceptions only; none are modelled). Writing Compare
/// clears the pending timer interrupt (Cause bit 15). Unmodelled registers ignore writes.
inline void cop0_mtc0(recomp::rt::Ctx* ctx, u32 word, u32 v, u32 pending) {
    const u32 reg = (word >> 11) & 31u;
    const u64 now = cop0_now(ctx, pending);
    switch (reg) {
    case kC0Count:
        ctx->cop0_count_bias = v - static_cast<u32>(now);
        return;
    case kC0Status:
        cop0_perf_sync(ctx, now);  // counting up to here used the old mode
        ctx->cop0_status = v;
        ctx->next_event = 0;  // interrupts may have become deliverable (M2.2, ps2/events.h)
        return;
    case kC0Cause:
        ctx->cop0_cause = v;
        return;
    case kC0Epc:
        ctx->cop0_epc = v;
        return;
    case kC0Compare:
        ctx->cop0_regs[reg] = v;
        ctx->cop0_cause &= ~kCop0CauseTimer;
        return;
    case kC0BadVAddr:
        return;
    case kC0Perf:
        cop0_perf_sync(ctx, now);
        if (!(word & 1u)) {  // MTPS: only index 0 is PCCR
            if (((word >> 1) & 31u) == 0) ctx->cop0_pccr = v & kPccrWritable;
            return;
        }
        ((word & 2u) ? ctx->cop0_pcr1 : ctx->cop0_pcr0) = v;  // MTPC: index parity
        return;
    default:
        if (cop0_modelled(reg)) ctx->cop0_regs[reg] = v;
        return;
    }
}


// -------------------------------------------------------------------------------------- COP1
// EE FPU semantics over raw register bits (Ctx::fpr[32], fcr31, acc), shared by the interpreter
// and the emitted code. The arithmetic is ps2/ps2float.h; this section adds the register-file
// rules and the FCR31 flag model. Everything below was derived from the real-hardware
// recordings in ps2autotests cpu/ee_fpu/*.expected (ISC; rows embedded in
// tests/unit/cop1_test.cpp) and ps2tek "FPU"; nothing is taken from an emulator.
//
// FCR0 (implementation/revision) reads 0x00002E30 and ignores writes (fcr.expected "Update
// fcr0"). CFC1 of control registers 0..15 returns FCR0, 16..31 return FCR31 (fcr.expected
// "Initial": fcr1..fcr15 = 00002e30, fcr16..fcr30 = FCR31's value).
//
// FCR31 (fcr.expected, transfer.expected "ctc1: ... 0183c079"):
//   bit 0 and bit 24 read as 1 and cannot be cleared;
//   bit 23 = C, the condition bit written by C.cond.S and read by BC1F/BC1T;
//   bits 17..14 = cause I, D, O, U; bits 6..3 = sticky SI, SD, SO, SU;
//   every other bit reads as 0 and ignores writes (RM, enables, FS/FO/FN, FCC1-7).
// Ctx::fcr31 is zeroed by ctx_reset; the fixed ones are applied on read, so no init is needed.
//
// Flag situations recorded on hardware (fcr.expected "Flag situations", each from FCR31 = 0):
//   sqrt(-1)        -> I cause + SI          0/0 -> I cause + SI      1/0 -> D cause + SD
//   0x7F800001*2 (add)  and FLT_MAX^2 (mul)  -> O cause + SO
//   FLT_MIN / 3 (div, result +0)             -> no flag at all: DIV does not raise U.
// UNVERIFIED (no recording distinguishes them):
//   - whether an operation CLEARS a cause bit it did not raise. Modelled: ADD/SUB/MUL/MADD/
//     MSUB and their ACC forms rewrite the O and U cause bits; DIV/SQRT/RSQRT rewrite D and I;
//     sticky bits are only ever set (or written by CTC1).
//   - U from ADD/SUB/MUL and the madd family (never observed; modelled from ps2float's U).
//   - O from DIV/RSQRT (never observed; modelled as not raised, like U).
//   - RSQRT's flags (not recorded): I for a negative ft or 0/0, D for a zero ft.
//   - ABS/NEG/MOV/MAX/MIN/CVT/C.cond leave the flags alone.
//   - CTC1 to control registers 1..30 (only 0 and 31 were recorded): ignored.
inline constexpr u32 kFcr0Value = 0x00002E30u;
inline constexpr u32 kFcr31Fixed = 0x01000001u;
inline constexpr u32 kFcr31Writable = 0x0083C078u;
inline constexpr u32 kFcr31C = 1u << 23;
inline constexpr u32 kFcr31CauseI = 1u << 17;
inline constexpr u32 kFcr31CauseD = 1u << 16;
inline constexpr u32 kFcr31CauseO = 1u << 15;
inline constexpr u32 kFcr31CauseU = 1u << 14;
inline constexpr u32 kFcr31StickyI = 1u << 6;
inline constexpr u32 kFcr31StickyD = 1u << 5;
inline constexpr u32 kFcr31StickyO = 1u << 4;
inline constexpr u32 kFcr31StickyU = 1u << 3;

/// CFC1 rt, $reg: the 32-bit value (the caller sign-extends it into rt like any 32-bit result).
constexpr u32 cfc1(u32 fcr31, u32 reg) {
    return (reg & 31u) < 16u ? kFcr0Value : ((fcr31 & kFcr31Writable) | kFcr31Fixed);
}
/// CTC1 rt, $reg: the new FCR31 (unchanged unless reg == 31).
constexpr u32 ctc1(u32 fcr31, u32 reg, u32 value) {
    return (reg & 31u) == 31u ? ((value & kFcr31Writable) | kFcr31Fixed) : fcr31;
}
/// The C bit, as BC1T tests it (BC1F tests its negation).
constexpr bool fpu_cond(u32 fcr31) { return (fcr31 & kFcr31C) != 0; }

namespace detail {
/// Rewrites the O/U cause bits from a ps2float result and ORs the sticky ones.
constexpr u32 fpu_flags_ou(u32 fcr31, u8 f) {
    fcr31 &= ~(kFcr31CauseO | kFcr31CauseU);
    if (f & ps2::ps2f::Flag::O) fcr31 |= kFcr31CauseO | kFcr31StickyO;
    if (f & ps2::ps2f::Flag::U) fcr31 |= kFcr31CauseU | kFcr31StickyU;
    return fcr31;
}
/// Rewrites the D/I cause bits from a ps2float result and ORs the sticky ones.
constexpr u32 fpu_flags_di(u32 fcr31, u8 f) {
    fcr31 &= ~(kFcr31CauseD | kFcr31CauseI);
    if (f & ps2::ps2f::Flag::D) fcr31 |= kFcr31CauseD | kFcr31StickyD;
    if (f & ps2::ps2f::Flag::I) fcr31 |= kFcr31CauseI | kFcr31StickyI;
    return fcr31;
}
}  // namespace detail

// Arithmetic: raw operand bits in, raw result bits out, FCR31 updated in place. The ACC forms
// (ADDA/SUBA/MULA/MADDA/MSUBA) are the same helpers with the result stored to Ctx::acc;
// MADD/MSUB read Ctx::acc and write fd only (muldiv.expected: ACC unchanged after MADD.S).
inline u32 add_s(u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::add(ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_ou(fcr31, r.flags);
    return r.v.bits;
}
inline u32 sub_s(u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::sub(ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_ou(fcr31, r.flags);
    return r.v.bits;
}
/// fs * ft; ft is the Booth-encoded multiplier (ps2float.h).
inline u32 mul_s(u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::mul(ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_ou(fcr31, r.flags);
    return r.v.bits;
}
/// acc + fs * ft (not fused).
inline u32 madd_s(u32 acc, u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::madd(ps2::ps2float{acc}, ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_ou(fcr31, r.flags);
    return r.v.bits;
}
/// acc - fs * ft (not fused).
inline u32 msub_s(u32 acc, u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::msub(ps2::ps2float{acc}, ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_ou(fcr31, r.flags);
    return r.v.bits;
}
/// fs / ft. D for x/0, I for 0/0 (fcr.expected); U never reaches FCR31 from a divide.
inline u32 div_s(u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::div(ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_di(fcr31, r.flags);
    return r.v.bits;
}
/// SQRT.S fd, ft (the R5900 reads ft). I for a negative operand (fcr.expected "sqrt(-1)").
inline u32 sqrt_s(u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::sqrt(ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_di(fcr31, r.flags);
    return r.v.bits;
}
/// RSQRT.S fd, fs, ft = fs / sqrt(|ft|).
inline u32 rsqrt_s(u32 fs, u32 ft, u32& fcr31) {
    const ps2::ps2f::Result r = ps2::ps2f::rsqrt(ps2::ps2float{fs}, ps2::ps2float{ft});
    fcr31 = detail::fpu_flags_di(fcr31, r.flags);
    return r.v.bits;
}
// Pure bit operations: no flags, no flushing (arithmetic.expected: "abs 7f800000: 7f800000",
// "neg CF_MIN_EXP: 80000001", "mov CF_GARBAGE1: 00001337").
constexpr u32 abs_s(u32 fs) { return fs & 0x7FFFFFFFu; }
constexpr u32 neg_s(u32 fs) { return fs ^ 0x80000000u; }
/// MAX.S / MIN.S: raw sign-magnitude compare, -0 < +0, the chosen operand's bits unchanged.
constexpr u32 max_s(u32 fs, u32 ft) { return ps2::ps2f::max(ps2::ps2float{fs}, ps2::ps2float{ft}).bits; }
constexpr u32 min_s(u32 fs, u32 ft) { return ps2::ps2f::min(ps2::ps2float{fs}, ps2::ps2float{ft}).bits; }
/// CVT.W.S: truncate toward zero, |x| >= 2^31 saturates to 0x7FFFFFFF / 0x80000000
/// (convert.expected: "cvt.w.s 4f000000: 7fffffff", "ceffffff: 80000080", "bfc00000: ffffffff").
constexpr u32 cvt_w_s(u32 fs) { return static_cast<u32>(ps2::ps2f::ftoi(ps2::ps2float{fs}, 0)); }
/// CVT.S.W: signed int -> float, truncated ("cvt.s.w 7fffffff: 4effffff").
inline u32 cvt_s_w(u32 fs) { return ps2::ps2f::itof(static_cast<s32>(fs), 0).bits; }
// C.cond.S: set or clear C (bit 23). Exponent-0 values compare as zero, +0 == -0, exponent 0xFF
// orders by raw magnitude (compare.expected).
constexpr u32 set_fpu_cond(u32 fcr31, bool c) { return c ? (fcr31 | kFcr31C) : (fcr31 & ~kFcr31C); }
constexpr u32 c_f_s(u32 fcr31) { return set_fpu_cond(fcr31, false); }
constexpr u32 c_eq_s(u32 fcr31, u32 fs, u32 ft) {
    return set_fpu_cond(fcr31, ps2::ps2f::eq(ps2::ps2float{fs}, ps2::ps2float{ft}));
}
constexpr u32 c_lt_s(u32 fcr31, u32 fs, u32 ft) {
    return set_fpu_cond(fcr31, ps2::ps2f::lt(ps2::ps2float{fs}, ps2::ps2float{ft}));
}
constexpr u32 c_le_s(u32 fcr31, u32 fs, u32 ft) {
    return set_fpu_cond(fcr31, ps2::ps2f::le(ps2::ps2float{fs}, ps2::ps2float{ft}));
}

// -------------------------------------------------------------------------------------- COP2
// VU0 in macro mode (M1.7): the EE issues VU0 upper/lower operations as COP2 instructions. The
// helpers work on raw u128 VF values (x = w[0] .. w = w[3]) and on the control-register array
// Ctx::vi[32]; flags are updated through references, exactly as the COP1 section passes FCR31,
// so the interpreter and emitted code agree by construction. VF0 reads as kVf0 and is never
// written; vi[0] is never written. Helpers take the destination's old value and return the
// whole new register (fields outside `dest` unchanged); the caller drops writes to vf0/vi0.
//
// Sources: ps2tek "Vector Unit (VU)" (registers, MAC/clip/status layouts, FDIV flag meanings,
// VF0/VI0), ps2tek "EE Instruction Decoding" COP2 tables, and the real-hardware recordings in
// ps2autotests (ISC): tests/cpu/vu0_macro/{integer,transfer}.expected (every row replayed in
// tests/unit/vu0_macro_test.cpp) plus the micro-mode recordings tests/vu/upper/clip.expected
// (CLIP) and tests/vu/lower/random.expected (RINIT/RXOR/RNEXT/RGET), whose operations are the
// ones VU0 executes in macro mode. Nothing is taken from an emulator.
//
// Recorded (transfer.expected, "ctc2 -> viNN" = CTC2 of 0xFFFFFFFF then CFC2):
//   vi00 reads 0; vi01..15 keep 16 bits (0000ffff); status keeps only the sticky bits 6..11
//   (00000fc0); MAC ignores writes (00000000); clipping keeps 24 bits (00ffffff); vi19 reads
//   00002e30 and vi24 00000c0c; vi23/vi25/FBRST/VPU-STAT read 0; R keeps the 23 mantissa bits
//   (007fffff); I and Q keep 32 bits; CMSAR0 and CMSAR1 keep 16 bits (0000ffff).
//   CFC2 sign-extends the 32-bit value into rt's low doubleword and keeps rt's upper
//   doubleword ("cfc2: 12345678 12345678 ffffffff ffffffff"); QMTC2/LQC2 to vf0 are ignored
//   and QMFC2 of vf0 gives 3f800000 00000000 00000000 00000000.
//   integer.expected: VIADD/VISUB/VIADDI/VIAND/VIOR are 16-bit, VIADDI's imm5 is sign-extended,
//   a write to vi00 is dropped, and none of them touches status/MAC/clip.
//   random.expected: RINIT R <- fs.fsf & 0x7FFFFF, RXOR R <- (R ^ fs.fsf) & 0x7FFFFF, RGET/RNEXT
//   return 0x3F800000 | R, RNEXT first steps R to ((R << 1) | (bit 22 ^ bit 4)) & 0x7FFFFF.
//   clip.expected (basic rows): +x when fs.x > |ft.w|, -x when fs.x < -|ft.w| (likewise y, z),
//   six new bits shifted in at the bottom of the 24-bit clipping register.
//
// Modelled from ps2tek, no hardware row (UNVERIFIED, listed in the M1.7 report):
//   - FMAC arithmetic (ADD/SUB/MUL/MADD/MSUB, ACC and bc/q/i forms, OPMULA/OPMSUB) uses the
//     EE-FPU-derived ps2float ops unchanged: no vu0_macro recording holds a float result, so
//     the VU FMAC's own rounding/Booth/overflow details could not be re-derived. MUL passes ft
//     as the multiplier; MADD/MSUB are never fused, like COP1.
//   - MAC flags: per written field Z/S/U/O from the ps2float result flags; fields outside
//     `dest` get 0. Status bits 0..3 = OR of the MAC groups, sticky bits 6..9 OR'ed in; I/D
//     (bits 4/5) untouched by FMAC ops. MAX/MINI, ABS, MOVE, MR32, FTOI/ITOF, CLIP and the
//     integer ops leave MAC/status alone.
//   - FDIV (DIV/SQRT/RSQRT): Q written at once (no latency in macro mode, WAITQ is a no-op);
//     each rewrites status I and D and ORs IS/DS; SQRT clears D ("always cleared on SQRT").
//   - FTOIn/ITOFn: ps2float ftoi (truncate, saturate) / itof, as CVT.W.S / CVT.S.W.
//   - VU0 data memory wraps at 4 KB (address = vi * 16 & 0xFFF); ILWR with several dest bits
//     reads the first selected field (x first); ISWR writes the zero-extended 16-bit value to
//     every selected field.
//   - OPMULA/OPMSUB compute x, y, z only; a w bit in dest keeps the old w and yields no flags.
//   - CTC2 status keeps the current flags (bits 0..5) and replaces the sticky bits.
//   - Interlock (.I on QMFC2/QMTC2/CFC2/CTC2) and BC2x test "VU0 micro program running",
//     which is never true at M1 (VCALLMS/VCALLMSR hand over and stop: micro mode is M5), so
//     the interlock is a no-op and BC2F is always taken, BC2T never.
inline constexpr u32 kViStatus = 16;
inline constexpr u32 kViMac = 17;
inline constexpr u32 kViClip = 18;
inline constexpr u32 kViR = 20;
inline constexpr u32 kViI = 21;
inline constexpr u32 kViQ = 22;
inline constexpr u32 kViTpc = 26;
inline constexpr u32 kViCmsar0 = 27;
inline constexpr u32 kViFbrst = 28;
inline constexpr u32 kViVpuStat = 29;
inline constexpr u32 kViCmsar1 = 31;
inline constexpr u32 kVuStatusWritable = 0x00000FC0u;
inline constexpr u32 kVuRMask = 0x007FFFFFu;
inline constexpr u32 kVuOne = 0x3F800000u;
inline constexpr u32 kVu0MemMask = 0x00000FFFu;
/// VF0: x = y = z = 0.0, w = 1.0.
inline constexpr u128 kVf0 = {{0ull, 0x3F80000000000000ull}};

/// True when `dest` (bit 3 = x .. bit 0 = w) selects field i (0 = x .. 3 = w).
constexpr bool vsel(u32 dest, int i) { return ((dest >> (3 - i)) & 1u) != 0; }
/// All four fields = v.w[bc] (the bc forms' ft operand).
inline u128 vbc(const u128& v, u32 bc) {
    u128 r;
    r.w[0] = r.w[1] = r.w[2] = r.w[3] = v.w[bc & 3u];
    return r;
}
/// All four fields = x (the q/i forms' operand).
inline u128 vsplat(u32 x) {
    u128 r;
    r.w[0] = r.w[1] = r.w[2] = r.w[3] = x;
    return r;
}
/// old with the fields selected by `dest` replaced from v (VMOVE, and every masked write).
inline u128 vmerge(const u128& old, const u128& v, u32 dest) {
    u128 r = old;
    for (int i = 0; i < 4; ++i) {
        if (vsel(dest, i)) r.w[i] = v.w[i];
    }
    return r;
}

namespace detail {
/// MAC bits of field i from a ps2float result's flags (O 15-i, U 11-i, S 7-i, Z 3-i).
constexpr u32 vu_mac_bits(int i, u8 f) {
    u32 m = 0;
    if (f & ps2::ps2f::Flag::Z) m |= 1u << (3 - i);
    if (f & ps2::ps2f::Flag::S) m |= 1u << (7 - i);
    if (f & ps2::ps2f::Flag::U) m |= 1u << (11 - i);
    if (f & ps2::ps2f::Flag::O) m |= 1u << (15 - i);
    return m;
}
/// Status bits 0..3 from the MAC groups, sticky 6..9 OR'ed, I/D and their sticky bits kept.
constexpr u32 vu_status_from_mac(u32 status, u32 mac) {
    u32 cur = 0;
    if (mac & 0x000Fu) cur |= 1u;  // Z
    if (mac & 0x00F0u) cur |= 2u;  // S
    if (mac & 0x0F00u) cur |= 4u;  // U
    if (mac & 0xF000u) cur |= 8u;  // O
    return ((status & 0xFF0u) | cur | (cur << 6)) & 0xFFFu;
}
/// Status after an FDIV op: I (bit 4) and D (bit 5) rewritten, IS/DS (10/11) OR'ed.
constexpr u32 vu_status_fdiv(u32 status, u8 f) {
    status &= ~0x30u;
    if (f & ps2::ps2f::Flag::I) status |= 0x10u | 0x400u;
    if (f & ps2::ps2f::Flag::D) status |= 0x20u | 0x800u;
    return status & 0xFFFu;
}
enum class Fmac : u8 { Add, Sub, Mul, Madd, Msub };
/// One FMAC op over the selected fields; acc is read by Madd/Msub only.
inline u128 vu_fmac(Fmac k, const u128& old, const u128& acc, const u128& fs, const u128& ft, u32 dest, u32& mac,
                    u32& status) {
    u128 r = old;
    u32 m = 0;
    for (int i = 0; i < 4; ++i) {
        if (!vsel(dest, i)) continue;
        const ps2::ps2float a{fs.w[i]};
        const ps2::ps2float b{ft.w[i]};
        ps2::ps2f::Result x{};
        switch (k) {
        case Fmac::Add: x = ps2::ps2f::add(a, b); break;
        case Fmac::Sub: x = ps2::ps2f::sub(a, b); break;
        case Fmac::Mul: x = ps2::ps2f::mul(a, b); break;
        case Fmac::Madd: x = ps2::ps2f::madd(ps2::ps2float{acc.w[i]}, a, b); break;
        case Fmac::Msub: x = ps2::ps2f::msub(ps2::ps2float{acc.w[i]}, a, b); break;
        }
        r.w[i] = x.v.bits;
        m |= vu_mac_bits(i, x.flags);
    }
    mac = m;
    status = vu_status_from_mac(status, mac);
    return r;
}
/// The OPMULA/OPMSUB operand rotation: field i (x, y, z) takes v[(i + shift) % 3].
inline u128 vu_cross(const u128& v, int shift) {
    u128 r = v;
    for (int i = 0; i < 3; ++i) r.w[i] = v.w[(i + shift) % 3];
    return r;
}
}  // namespace detail

// FMAC arithmetic. `old` = the destination's current value (fd or ACC); `ft` = the second
// operand as a vector (a register, vbc(reg, bc), or vsplat(Q or I)). MAC and status updated.
inline u128 vadd(const u128& old, const u128& fs, const u128& ft, u32 dest, u32& mac, u32& status) {
    return detail::vu_fmac(detail::Fmac::Add, old, old, fs, ft, dest, mac, status);
}
inline u128 vsub(const u128& old, const u128& fs, const u128& ft, u32 dest, u32& mac, u32& status) {
    return detail::vu_fmac(detail::Fmac::Sub, old, old, fs, ft, dest, mac, status);
}
inline u128 vmul(const u128& old, const u128& fs, const u128& ft, u32 dest, u32& mac, u32& status) {
    return detail::vu_fmac(detail::Fmac::Mul, old, old, fs, ft, dest, mac, status);
}
/// acc + fs * ft (not fused).
inline u128 vmadd(const u128& old, const u128& acc, const u128& fs, const u128& ft, u32 dest, u32& mac, u32& status) {
    return detail::vu_fmac(detail::Fmac::Madd, old, acc, fs, ft, dest, mac, status);
}
/// acc - fs * ft (not fused).
inline u128 vmsub(const u128& old, const u128& acc, const u128& fs, const u128& ft, u32 dest, u32& mac, u32& status) {
    return detail::vu_fmac(detail::Fmac::Msub, old, acc, fs, ft, dest, mac, status);
}
/// VOPMULA.xyz ACC, fs, ft: ACC.x = fs.y*ft.z, ACC.y = fs.z*ft.x, ACC.z = fs.x*ft.y.
inline u128 vopmula(const u128& old, const u128& fs, const u128& ft, u32 dest, u32& mac, u32& status) {
    return detail::vu_fmac(detail::Fmac::Mul, old, old, detail::vu_cross(fs, 1), detail::vu_cross(ft, 2), dest & 0xEu,
                           mac, status);
}
/// VOPMSUB.xyz fd, fs, ft: fd.x = ACC.x - fs.y*ft.z, fd.y = ACC.y - fs.z*ft.x, fd.z = ACC.z - fs.x*ft.y.
inline u128 vopmsub(const u128& old, const u128& acc, const u128& fs, const u128& ft, u32 dest, u32& mac,
                    u32& status) {
    return detail::vu_fmac(detail::Fmac::Msub, old, acc, detail::vu_cross(fs, 1), detail::vu_cross(ft, 2),
                           dest & 0xEu, mac, status);
}
// Field ops without flags.
inline u128 vmax(const u128& old, const u128& fs, const u128& ft, u32 dest) {
    u128 r = old;
    for (int i = 0; i < 4; ++i) {
        if (vsel(dest, i)) r.w[i] = max_s(fs.w[i], ft.w[i]);
    }
    return r;
}
inline u128 vmini(const u128& old, const u128& fs, const u128& ft, u32 dest) {
    u128 r = old;
    for (int i = 0; i < 4; ++i) {
        if (vsel(dest, i)) r.w[i] = min_s(fs.w[i], ft.w[i]);
    }
    return r;
}
inline u128 vabs(const u128& old, const u128& fs, u32 dest) {
    u128 r = old;
    for (int i = 0; i < 4; ++i) {
        if (vsel(dest, i)) r.w[i] = fs.w[i] & 0x7FFFFFFFu;
    }
    return r;
}
/// VFTOI0/4/12/15: fs * 2^shift truncated toward zero, saturating.
inline u128 vftoi(const u128& old, const u128& fs, u32 dest, u32 shift) {
    u128 r = old;
    for (int i = 0; i < 4; ++i) {
        if (vsel(dest, i)) r.w[i] = static_cast<u32>(ps2::ps2f::ftoi(ps2::ps2float{fs.w[i]}, shift));
    }
    return r;
}
/// VITOF0/4/12/15: signed int / 2^shift, truncated to a ps2float.
inline u128 vitof(const u128& old, const u128& fs, u32 dest, u32 shift) {
    u128 r = old;
    for (int i = 0; i < 4; ++i) {
        if (vsel(dest, i)) r.w[i] = ps2::ps2f::itof(static_cast<s32>(fs.w[i]), shift).bits;
    }
    return r;
}
/// VMR32: ft.x = fs.y, ft.y = fs.z, ft.z = fs.w, ft.w = fs.x (masked).
inline u128 vmr32(const u128& old, const u128& fs, u32 dest) {
    u128 rot;
    rot.w[0] = fs.w[1];
    rot.w[1] = fs.w[2];
    rot.w[2] = fs.w[3];
    rot.w[3] = fs.w[0];
    return vmerge(old, rot, dest);
}
/// VCLIPw.xyz fs, ft.w: the new 24-bit clipping register (clip.expected).
inline u32 vclip(u32 clip, const u128& fs, u32 w) {
    const ps2::ps2float pos{w & 0x7FFFFFFFu};
    const ps2::ps2float neg{w | 0x80000000u};
    u32 bits = 0;
    for (int i = 0; i < 3; ++i) {
        const ps2::ps2float v{fs.w[i]};
        if (ps2::ps2f::lt(pos, v)) bits |= 1u << (2 * i);      // +x / +y / +z
        if (ps2::ps2f::lt(v, neg)) bits |= 1u << (2 * i + 1);  // -x / -y / -z
    }
    return ((clip << 6) | bits) & 0x00FFFFFFu;
}
// FDIV unit: returns the new Q; status I/D rewritten.
inline u32 vdiv(u32 fs, u32 ft, u32& status) {
    const ps2::ps2f::Result r = ps2::ps2f::div(ps2::ps2float{fs}, ps2::ps2float{ft});
    status = detail::vu_status_fdiv(status, r.flags);
    return r.v.bits;
}
inline u32 vsqrt(u32 ft, u32& status) {
    const ps2::ps2f::Result r = ps2::ps2f::sqrt(ps2::ps2float{ft});
    status = detail::vu_status_fdiv(status, static_cast<u8>(r.flags & ps2::ps2f::Flag::I));
    return r.v.bits;
}
inline u32 vrsqrt(u32 fs, u32 ft, u32& status) {
    const ps2::ps2f::Result r = ps2::ps2f::rsqrt(ps2::ps2float{fs}, ps2::ps2float{ft});
    status = detail::vu_status_fdiv(status, r.flags);
    return r.v.bits;
}
// Integer unit: 16-bit results (integer.expected).
constexpr u32 viadd(u32 is, u32 it) { return (is + it) & 0xFFFFu; }
constexpr u32 visub(u32 is, u32 it) { return (is - it) & 0xFFFFu; }
constexpr u32 viaddi(u32 is, s32 imm5) { return (is + static_cast<u32>(imm5)) & 0xFFFFu; }
constexpr u32 viand(u32 is, u32 it) { return is & it & 0xFFFFu; }
constexpr u32 vior(u32 is, u32 it) { return (is | it) & 0xFFFFu; }
/// VLQI/VSQI post-increment and VLQD/VSQD pre-decrement of the address register.
constexpr u32 vi_inc(u32 v) { return (v + 1u) & 0xFFFFu; }
constexpr u32 vi_dec(u32 v) { return (v - 1u) & 0xFFFFu; }
/// VMTIR it, fs.fsf: the low 16 bits of the field.
constexpr u32 vmtir(u32 field) { return field & 0xFFFFu; }
/// VMFIR.dest ft, is: every selected field = sign-extended is.
inline u128 vmfir(const u128& old, u32 is, u32 dest) {
    return vmerge(old, vsplat(static_cast<u32>(static_cast<s32>(static_cast<s16>(is & 0xFFFFu)))), dest);
}
// R register (random.expected).
constexpr u32 vrinit(u32 field) { return field & kVuRMask; }
constexpr u32 vrxor(u32 r, u32 field) { return (r ^ field) & kVuRMask; }
constexpr u32 vrnext(u32 r) { return ((r << 1) | (((r >> 22) ^ (r >> 4)) & 1u)) & kVuRMask; }
inline u128 vrget(const u128& old, u32 r, u32 dest) { return vmerge(old, vsplat(kVuOne | (r & kVuRMask)), dest); }
// VU0 data memory (Ctx::vu0_mem), 16-byte units, wrapping at 4 KB.
constexpr u32 vu0_addr(u32 vi) { return ((vi & 0xFFFFu) << 4) & kVu0MemMask; }
inline u128 vu0_load(const u8* mem, u32 vi) {
    u128 v;
    const u8* p = mem + vu0_addr(vi);
    for (int i = 0; i < 16; ++i) v.b[i] = p[i];
    return v;
}
/// Stores the fields of v selected by `dest` at vi.
inline void vu0_store(u8* mem, u32 vi, const u128& v, u32 dest) {
    u8* p = mem + vu0_addr(vi);
    for (int i = 0; i < 4; ++i) {
        if (!vsel(dest, i)) continue;
        for (int k = 0; k < 4; ++k) p[4 * i + k] = static_cast<u8>(v.w[i] >> (8 * k));
    }
}
/// VILWR.dest it, (is): the low 16 bits of the first selected field.
inline u32 vilwr(const u8* mem, u32 is, u32 dest) {
    int f = 0;
    while (f < 3 && !vsel(dest, f)) ++f;
    const u128 v = vu0_load(mem, is);
    return v.w[f] & 0xFFFFu;
}
/// VISWR.dest it, (is): zero-extended it into every selected field.
inline void viswr(u8* mem, u32 is, u32 it, u32 dest) { vu0_store(mem, is, vsplat(it & 0xFFFFu), dest); }
// Transfers.
/// CFC2 rt, vi(reg): the 32-bit value (the caller sign-extends it into rt).
constexpr u32 cfc2(const u32* vi, u32 reg) {
    reg &= 31u;
    if (reg == 0) return 0;
    if (reg < 16) return vi[reg] & 0xFFFFu;
    switch (reg) {
    case kViStatus: return vi[reg] & 0xFFFu;
    case kViMac: return vi[reg] & 0xFFFFu;
    case kViClip: return vi[reg] & 0xFFFFFFu;
    case 19: return 0x00002E30u;  // transfer.expected "ctc2 -> vi19: 00002e30"
    case kViR: return vi[reg] & kVuRMask;
    case kViI:
    case kViQ: return vi[reg];
    case 24: return 0x00000C0Cu;  // transfer.expected "ctc2 -> vi24: 00000c0c"
    case kViTpc:
    case kViCmsar0:
    case kViCmsar1: return vi[reg] & 0xFFFFu;
    default: return 0;  // 23, 25, FBRST, VPU-STAT (VU0/VU1 idle), 30
    }
}
/// CTC2 rt, vi(reg): updates the register file; writes to read-only registers are dropped.
/// CMSAR1 (31) is stored; on hardware the write also starts VU1, which is M5 (the interpreter
/// logs it, the emitter hands that write over).
inline void ctc2(u32* vi, u32 reg, u32 value) {
    reg &= 31u;
    if (reg == 0) return;
    if (reg < 16) {
        vi[reg] = value & 0xFFFFu;
        return;
    }
    switch (reg) {
    case kViStatus: vi[reg] = (vi[reg] & 0x3Fu) | (value & kVuStatusWritable); break;
    case kViClip: vi[reg] = value & 0xFFFFFFu; break;
    case kViR: vi[reg] = value & kVuRMask; break;
    case kViI:
    case kViQ: vi[reg] = value; break;
    case kViCmsar0:
    case kViCmsar1: vi[reg] = value & 0xFFFFu; break;
    default: break;  // MAC, 19, 23..26, FBRST, VPU-STAT, 30: read-only or constant
    }
}
/// BC2F/BC2T condition: VU0 busy (VPU-STAT bit 0). Never set at M1 (see the section header).
constexpr bool vu0_busy(u32 vpu_stat) { return (vpu_stat & 1u) != 0; }

}  // namespace ps2::ops
