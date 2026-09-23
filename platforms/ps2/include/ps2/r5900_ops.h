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
/// MTSAB: byte shift amount, SA = ((rs ^ imm) & 15) * 8.
constexpr u32 mtsab(u32 rs, u32 imm) { return ((rs ^ imm) & 0xFu) << 3; }
/// MTSAH: halfword shift amount, SA = ((rs ^ imm) & 7) * 16.
constexpr u32 mtsah(u32 rs, u32 imm) { return ((rs ^ imm) & 0x7u) << 4; }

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
