// MMI (M1.4): the 128-bit multimedia instructions, PMFHL/PMTHL, PLZCW, QFSRV and the packed
// shifts, checked three ways against one set of vectors:
//   1. the ps2::ops lane helpers directly (platforms/ps2/include/ps2/r5900_ops.h),
//   2. the fallback interpreter executing the encoded instruction (whole 128-bit rd, HI, LO),
//   3. the emitter: the generated C++ for each op calls the same helper with the same operands
//      in the same order as the interpreter (parity by construction).
//
// Vector provenance. The tables below are rows of the ps2autotests conformance target's
// hardware recordings (third_party/ps2autotests, ISC, see TARGETS.md / LICENSES.md):
// tests/cpu/ee_simd/{arithmetic,compare,logic,shuffle,muldiv,funnel}.expected, with the operand
// values reconstructed from the drivers (ee_simd/shared.h constants; a decimal operand such as
// `-1` is the ee_simd SET_U32 value: sign-extended to 64 bits and copied to both doublewords).
// For every op the rows cover a typical value, the packed saturation/boundary patterns
// (C_P_S8/C_P_S16/C_P_S32) and a sign edge. They are the independent oracle: none of them was
// computed with the helpers under test. Hand-derived vectors for the rules that are easy to get
// wrong (saturation ranges, PABS of the minimum, compare masks, lane maps, HI/LO placement,
// divide conventions, PMFHL.SLW, QFSRV/SA, shift widths) follow the tables.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <set>
#include <string>
#include <vector>

#include "emit/emit.h"
#include "ingest/ingest.h"
#include "lift/ir.h"
#include "lift/r5900/ee_decode.h"
#include "lift/r5900/lift.h"
#include "ps2/interp.h"
#include "ps2/mmio.h"
#include "ps2/r5900_ops.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "support/asm.h"

using namespace recomp;
using namespace recomp::rt;
using recomp::test::mk_itype;
using recomp::test::mk_rtype;
namespace ops = ps2::ops;

namespace {

namespace opc = ps2::ee::opc;
namespace sp = ps2::ee::opc::special;
namespace ri = ps2::ee::opc::regimm;
namespace mm = ps2::ee::opc::mmi;

constexpr u32 kBase = 0x00100000u;
constexpr u32 kBreak = mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK);

/// MMI word: `fn rd, rs, rt` with the sub-op (MMI0-3 / PMFHL variant) or shift amount in sa.
constexpr u32 MMI(u32 fn, u32 rd, u32 rs, u32 rt, u32 sub = 0) { return mk_rtype(opc::MMI, rs, rt, rd, sub, fn); }
/// REGIMM `sub rs, imm` (MTSAB / MTSAH).
constexpr u32 RI(u32 sub, u32 rs, s32 imm) { return mk_itype(opc::REGIMM, rs, sub, imm); }

// Encoding anchors, packed by hand from the field layout (op 0x1C, sa = sub-op, funct):
// paddw $3,$1,$2 = 0x1C<<26 | 1<<21 | 2<<16 | 3<<11 | 0x00<<6 | 0x08.
static_assert(MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW) == 0x70221808u);
// pmfhl.slw $3 = 0x1C<<26 | 3<<11 | 2<<6 | 0x30.
static_assert(MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SLW) == 0x700018B0u);
// qfsrv $3,$1,$2 = 0x1C<<26 | 1<<21 | 2<<16 | 3<<11 | 0x1B<<6 | 0x28.
static_assert(MMI(mm::MMI1, 3, 1, 2, mm::mmi1::QFSRV) == 0x70221EE8u);

/// A 128-bit value from its words in print order (w3 first), as the .expected files show them.
u128 W(u32 w3, u32 w2, u32 w1, u32 w0) {
    u128 r{};
    r.w[0] = w0;
    r.w[1] = w1;
    r.w[2] = w2;
    r.w[3] = w3;
    return r;
}
/// A 128-bit value from its doublewords, high first (HI/LO: d[0] = HI/LO, d[1] = HI1/LO1).
u128 D(u64 d1, u64 d0) {
    u128 r{};
    r.d[0] = d0;
    r.d[1] = d1;
    return r;
}
bool eq(const u128& a, const u128& b) { return a.d[0] == b.d[0] && a.d[1] == b.d[1]; }
std::string hex(const u128& v) {
    char buf[48];
    std::snprintf(buf, sizeof buf, "%08x %08x %08x %08x", v.w[3], v.w[2], v.w[1], v.w[0]);
    return buf;
}
#define CHECK128(got, want) CHECK_MESSAGE(eq((got), (want)), "got " << hex(got) << " want " << hex(want))

// The HI/LO every muldiv.expected row starts from (muldiv.cpp C_HILO): HI = 0x0123456789ABCDEF,
// LO = 0x123456789ABCDEF0, HI1 = 0x23456789ABCDEF01, LO1 = 0x456789ABCDEF0123.
const u128 kHiIn = D(0x23456789ABCDEF01ull, 0x0123456789ABCDEFull);
const u128 kLoIn = D(0x456789ABCDEF0123ull, 0x123456789ABCDEF0ull);

using BinFn = u128 (*)(u128, u128);
using UnFn = u128 (*)(u128);
using ImmFn = u128 (*)(u128, u32);
using MulFn = ops::MulHiLo128 (*)(u128, u128);
using MacFn = ops::MulHiLo128 (*)(u128, u128, u128, u128);
using DivFn = ops::HiLo128 (*)(u128, u128);

/// rd <- f(a, b). `a`/`b` are the two source operands in assembler order: rs, rt for every op
/// except PSLLVW/PSRLVW/PSRAVW, whose assembler form is `op rd, rt, rs` (so a = rt, b = rs).
struct BinRow {
    const char* op;
    BinFn fn;
    u32 word;  // rd = $3, rs = $1, rt = $2
    const char* label;
    u128 a, b, want;
};
/// rd <- f(rt).
struct UnRow {
    const char* op;
    UnFn fn;
    u32 word;  // rd = $3, rt = $2
    const char* label;
    u128 a, want;
};
/// rd <- f(rt, sa).
struct ImmRow {
    const char* op;
    ImmFn fn;
    u32 word;  // rd = $3, rt = $2, sa
    const char* label;
    u128 a;
    u32 sa;
    u128 want;
};
/// PLZCW rd, rs: rd0 is rd before the op (its upper half survives).
struct PlzRow {
    const char* label;
    u128 a, rd0, want;
};
/// rd, HI, LO <- f(rs, rt) (HI/LO start as kHiIn/kLoIn).
struct MulRow {
    const char* op;
    MulFn fn;
    u32 word;
    const char* label;
    u128 a, b, rd, hi, lo;
};
/// rd, HI, LO <- f(HI, LO, rs, rt) (HI/LO start as kHiIn/kLoIn).
struct MacRow {
    const char* op;
    MacFn fn;
    u32 word;
    const char* label;
    u128 a, b, rd, hi, lo;
};
/// HI, LO <- f(rs, rt).
struct DivRow {
    const char* op;
    DivFn fn;
    u32 word;  // rs = $1, rt = $2
    const char* label;
    u128 a, b, hi, lo;
};
/// PMFHI/PMFLO/PMFHL.* (rd = $3) and PMTHI/PMTLO/PMTHL.LW (rs = $3): register $3 starts as `d`.
struct RhlRow {
    const char* op;
    u32 word;
    const char* label;
    u128 d, hi_in, lo_in, rd, hi, lo;
};

// clang-format off

// rd <- f(a, b): ee_simd arithmetic/compare/logic/shuffle.expected
const BinRow kBin[] = {
    {"paddb", ops::paddb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffff00, 0xffffffff, 0xffffff00)},
    {"paddb", ops::paddb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd126, 0xdeadd126, 0xdeadd126, 0xdeadd126)},
    {"paddb", ops::paddb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef77eff, 0x68b3d677, 0xfe7f7e33, 0x007f92ff)},
    {"paddb", ops::paddb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfefed577, 0x1133d678, 0x11337efe, 0x00007fff)},
    {"paddb", ops::paddb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x91335577, 0x91335577, 0x7fffffff, 0x7fffffff)},
    {"paddb", ops::paddb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddh", ops::paddh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffff0000, 0xffffffff, 0xffff0000)},
    {"paddh", ops::paddh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0xdeadd226, 0xdeadd226)},
    {"paddh", ops::paddh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef77eff, 0x68b3d777, 0xff7f7f33, 0x017f92ff)},
    {"paddh", ops::paddh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfffed677, 0x1233d678, 0x12337ffe, 0x00007fff)},
    {"paddh", ops::paddh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x92335677, 0x92335677, 0x7fffffff, 0x7fffffff)},
    {"paddh", ops::paddh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddsb", ops::paddsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffff00, 0xffffffff, 0xffffff00)},
    {"paddsb", ops::paddsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd126, 0xdeadd126, 0xdeadd126, 0xdeadd126)},
    {"paddsb", ops::paddsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f7eff, 0x687fd677, 0xfe807e33, 0x808092ff)},
    {"paddsb", ops::paddsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7ffe7f77, 0x1133d678, 0x11337efe, 0x800080ff)},
    {"paddsb", ops::paddsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7f335577, 0x7f335577, 0x80ffffff, 0x80ffffff)},
    {"paddsb", ops::paddsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddsh", ops::paddsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffff0000, 0xffffffff, 0xffff0000)},
    {"paddsh", ops::paddsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0xdeadd226, 0xdeadd226)},
    {"paddsh", ops::paddsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7fff7eff, 0x68b3d777, 0xff7f7f33, 0x800092ff)},
    {"paddsh", ops::paddsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff7fff, 0x1233d678, 0x12337ffe, 0x80008000)},
    {"paddsh", ops::paddsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fff5677, 0x7fff5677, 0x8000ffff, 0x8000ffff)},
    {"paddsh", ops::paddsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddsw", ops::paddsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0x00000000, 0xffffffff, 0x00000000)},
    {"paddsw", ops::paddsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0xdeadd226, 0xdeadd226)},
    {"paddsw", ops::paddsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7fffffff, 0x68b3d777, 0xff807f33, 0x80000000)},
    {"paddsw", ops::paddsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fffffff, 0x1233d678, 0x12347ffe, 0x80000000)},
    {"paddsw", ops::paddsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fffffff, 0x7fffffff, 0x80000000, 0x80000000)},
    {"paddsw", ops::paddsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDSW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddub", ops::paddub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddub", ops::paddub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd1ff, 0xdeadd1ff, 0xdeadd1ff, 0xdeadd1ff)},
    {"paddub", ops::paddub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef7ffff, 0x68b3d6ff, 0xffffffff, 0xffff92ff)},
    {"paddub", ops::paddub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfeffd5ff, 0xffffd678, 0xffffffff, 0xff00ffff)},
    {"paddub", ops::paddub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x91ffffff, 0x91ffffff, 0xffffffff, 0xffffffff)},
    {"paddub", ops::paddub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"padduh", ops::padduh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"padduh", ops::padduh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0xdeadd226, 0xdeadd226)},
    {"padduh", ops::padduh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef7ffff, 0x68b3d777, 0xffffffff, 0xffff92ff)},
    {"padduh", ops::padduh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfffed677, 0xffffd678, 0xffffffff, 0xffffffff)},
    {"padduh", ops::padduh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x9233ffff, 0x9233ffff, 0xffffffff, 0xffffffff)},
    {"padduh", ops::padduh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"padduw", ops::padduw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"padduw", ops::padduw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0xdeadd226, 0xdeadd226)},
    {"padduw", ops::padduw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef87eff, 0x68b3d777, 0xffffffff, 0xffffffff)},
    {"padduw", ops::padduw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfffed677, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"padduw", ops::padduw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x92345677, 0x92345677, 0xffffffff, 0xffffffff)},
    {"padduw", ops::padduw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADDUW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"paddw", ops::paddw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0x00000000, 0xffffffff, 0x00000000)},
    {"paddw", ops::paddw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0xdeadd226, 0xdeadd226)},
    {"paddw", ops::paddw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef87eff, 0x68b3d777, 0xff807f33, 0x017f92ff)},
    {"paddw", ops::paddw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfffed677, 0x1233d678, 0x12347ffe, 0x00017fff)},
    {"paddw", ops::paddw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x92345677, 0x92345677, 0x7fffffff, 0x7fffffff)},
    {"paddw", ops::paddw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"padsbh", ops::padsbh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADSBH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffff0000, 0xffffffff, 0xfffffffe)},
    {"padsbh", ops::padsbh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADSBH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadd226, 0xdeadd226, 0x2153544a, 0x21535448)},
    {"padsbh", ops::padsbh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADSBH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xfef77eff, 0x68b3d777, 0x007f80cb, 0xff816e01)},
    {"padsbh", ops::padsbh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADSBH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfffed677, 0x1233d678, 0xedcb8000, 0x00008001)},
    {"padsbh", ops::padsbh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADSBH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x92335677, 0x92335677, 0x7fffffff, 0x80010001)},
    {"padsbh", ops::padsbh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PADSBH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0x00010001)},
    {"pmaxh", ops::pmaxh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000001, 0x00000000, 0x00000001)},
    {"pmaxh", ops::pmaxh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337)},
    {"pmaxh", ops::pmaxh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f7f7f, 0x567f5678, 0xffff7f34, 0x80ff127f)},
    {"pmaxh", ops::pmaxh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff7fff, 0x12345678, 0x12347fff, 0x8000ffff)},
    {"pmaxh", ops::pmaxh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fff5678, 0x7fff5678, 0xffff0000, 0xffff0000)},
    {"pmaxh", ops::pmaxh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7fff0000, 0x00000000, 0x7fff0000, 0x00000000)},
    {"pmaxw", ops::pmaxw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000001, 0x00000000, 0x00000001)},
    {"pmaxw", ops::pmaxw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337)},
    {"pmaxw", ops::pmaxw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f7f7f, 0x567f80ff, 0xffffffff, 0x80ff127f)},
    {"pmaxw", ops::pmaxw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff7fff, 0x12345678, 0x12347fff, 0x8000ffff)},
    {"pmaxw", ops::pmaxw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fffffff, 0x7fffffff, 0xffffffff, 0xffffffff)},
    {"pmaxw", ops::pmaxw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PMAXW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7fffffff, 0x00000000, 0x7fffffff, 0x00000000)},
    {"pminh", ops::pminh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pminh", ops::pminh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef)},
    {"pminh", ops::pminh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f78ff80, 0x123480ff, 0xff80ffff, 0x80808080)},
    {"pminh", ops::pminh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff5678, 0xffff8000, 0xffffffff, 0x80008000)},
    {"pminh", ops::pminh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x1234ffff, 0x1234ffff, 0x8000ffff, 0x8000ffff)},
    {"pminh", ops::pminh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x8000ffff, 0xffffffff, 0x8000ffff, 0xffffffff)},
    {"pminw", ops::pminw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pminw", ops::pminw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef)},
    {"pminw", ops::pminw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f78ff80, 0x12345678, 0xff807f34, 0x80808080)},
    {"pminw", ops::pminw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff5678, 0xffff8000, 0xffffffff, 0x80008000)},
    {"pminw", ops::pminw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x12345678, 0x12345678, 0x80000000, 0x80000000)},
    {"pminw", ops::pminw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PMINW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80000000, 0xffffffff, 0x80000000, 0xffffffff)},
    {"psubb", ops::psubb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubb", ops::psubb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x2253554e, 0x2253554c, 0x2253554a, 0x22535548)},
    {"psubb", ops::psubb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x000780ff, 0xbcb5d679, 0x007f80cb, 0x00816e01)},
    {"psubb", ops::psubb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x1335d678, 0xedcb8000, 0x00008101)},
    {"psubb", ops::psubb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x93355779, 0x7fffffff, 0x81010101)},
    {"psubb", ops::psubb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x01010101, 0xffffffff, 0xffffffff, 0x01010101)},
    {"psubh", ops::psubh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubh", ops::psubh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x2153544e, 0x2153544c, 0x2153544a, 0x21535448)},
    {"psubh", ops::psubh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00077fff, 0xbbb5d579, 0x007f80cb, 0xff816e01)},
    {"psubh", ops::psubh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x1235d678, 0xedcb8000, 0x00008001)},
    {"psubh", ops::psubh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x92355679, 0x7fffffff, 0x80010001)},
    {"psubh", ops::psubh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00010001, 0xffffffff, 0xffffffff, 0x00010001)},
    {"psubsb", ops::psubsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubsb", ops::psubsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x2253554e, 0x2253554c, 0x2253554a, 0x22535548)},
    {"psubsb", ops::psubsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00077f7f, 0xbcb57f79, 0x007f80cb, 0x00818080)},
    {"psubsb", ops::psubsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x13357f78, 0xedcb8000, 0x00008101)},
    {"psubsb", ops::psubsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x93355779, 0x7fffffff, 0x81010101)},
    {"psubsb", ops::psubsb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80010101, 0xffffffff, 0x7fffffff, 0x01010101)},
    {"psubsh", ops::psubsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubsh", ops::psubsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x2153544e, 0x2153544c, 0x2153544a, 0x21535448)},
    {"psubsh", ops::psubsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00077fff, 0xbbb57fff, 0x007f80cb, 0xff818000)},
    {"psubsh", ops::psubsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x12357fff, 0xedcb8000, 0x00008001)},
    {"psubsh", ops::psubsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x92355679, 0x7fffffff, 0x80010001)},
    {"psubsh", ops::psubsh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80000001, 0xffffffff, 0x7fffffff, 0x00010001)},
    {"psubsw", ops::psubsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubsw", ops::psubsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x2152544e, 0x2152544c, 0x2152544a, 0x21525448)},
    {"psubsw", ops::psubsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00067fff, 0xbbb4d579, 0x007f80cb, 0xff816e01)},
    {"psubsw", ops::psubsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x1234d678, 0xedcb8000, 0xffff8001)},
    {"psubsw", ops::psubsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x92345679, 0x7fffffff, 0x80000001)},
    {"psubsw", ops::psubsw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBSW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000001)},
    {"psubub", ops::psubub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubub", ops::psubub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psubub", ops::psubub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00070000, 0x00000000, 0x007f80cb, 0x00006e01)},
    {"psubub", ops::psubub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x00000078, 0xedcb8000, 0x00000000)},
    {"psubub", ops::psubub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x00000000, 0x7fffffff, 0x00000000)},
    {"psubub", ops::psubub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x01000000, 0xffffffff, 0x00ffffff, 0x00000000)},
    {"psubuh", ops::psubuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubuh", ops::psubuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psubuh", ops::psubuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00070000, 0x00000000, 0x007f80cb, 0x00006e01)},
    {"psubuh", ops::psubuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x00000000, 0xedcb8000, 0x00000000)},
    {"psubuh", ops::psubuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x00000000, 0x7fffffff, 0x00000000)},
    {"psubuh", ops::psubuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00010000, 0xffffffff, 0x0000ffff, 0x00000000)},
    {"psubuw", ops::psubuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubuw", ops::psubuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psubuw", ops::psubuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00067fff, 0x00000000, 0x007f80cb, 0x00000000)},
    {"psubuw", ops::psubuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x00000000, 0xedcb8000, 0x00000000)},
    {"psubuw", ops::psubuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x00000000, 0x7fffffff, 0x00000000)},
    {"psubuw", ops::psubuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PSUBUW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000001, 0xffffffff, 0x00000000, 0x00000000)},
    {"psubw", ops::psubw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psubw", ops::psubw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x2152544e, 0x2152544c, 0x2152544a, 0x21525448)},
    {"psubw", ops::psubw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00067fff, 0xbbb4d579, 0x007f80cb, 0xff816e01)},
    {"psubw", ops::psubw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0x1234d678, 0xedcb8000, 0xffff8001)},
    {"psubw", ops::psubw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x92345679, 0x7fffffff, 0x80000001)},
    {"psubw", ops::psubw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PSUBW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000001, 0xffffffff, 0xffffffff, 0x00000001)},
    {"pceqb", ops::pceqb, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqb", ops::pceqb, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqb", ops::pceqb, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xff000000, 0x00000000, 0xff000000, 0xff000000)},
    {"pceqb", ops::pceqb, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffff0000, 0x00000000, 0x000000ff, 0xffff0000)},
    {"pceqb", ops::pceqb, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqb", ops::pceqb, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqh", ops::pceqh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqh", ops::pceqh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqh", ops::pceqh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqh", ops::pceqh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffff0000, 0x00000000, 0x00000000, 0xffff0000)},
    {"pceqh", ops::pceqh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqh", ops::pceqh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqw", ops::pceqw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqw", ops::pceqw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqw", ops::pceqw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqw", ops::pceqw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqw", ops::pceqw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pceqw", ops::pceqw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PCEQW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pcgtb", ops::pcgtb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pcgtb", ops::pcgtb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pcgtb", ops::pcgtb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00ffffff, 0x0000ffff, 0x00ff0000, 0x00000000)},
    {"pcgtb", ops::pcgtb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x0000ff00, 0xffffffff, 0x00000000, 0x000000ff)},
    {"pcgtb", ops::pcgtb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xff000000, 0x00ffffff, 0xff000000, 0x00ffffff)},
    {"pcgtb", ops::pcgtb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00ffffff, 0x00000000, 0xff000000, 0xffffffff)},
    {"pcgth", ops::pcgth, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pcgth", ops::pcgth, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pcgth", ops::pcgth, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffffffff, 0x0000ffff, 0xffff0000, 0x00000000)},
    {"pcgth", ops::pcgth, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x0000ffff, 0xffffffff, 0x00000000, 0x00000000)},
    {"pcgth", ops::pcgth, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffff0000, 0x0000ffff, 0xffff0000, 0x0000ffff)},
    {"pcgth", ops::pcgth, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x0000ffff, 0x00000000, 0xffff0000, 0xffffffff)},
    {"pcgtw", ops::pcgtw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pcgtw", ops::pcgtw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pcgtw", ops::pcgtw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffffffff, 0x00000000, 0xffffffff, 0x00000000)},
    {"pcgtw", ops::pcgtw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffffffff, 0xffffffff, 0x00000000, 0x00000000)},
    {"pcgtw", ops::pcgtw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffffffff, 0x00000000, 0xffffffff, 0x00000000)},
    {"pcgtw", ops::pcgtw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PCGTW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0xffffffff, 0xffffffff)},
    {"pand", ops::pand, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PAND), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000001, 0x00000000, 0x00000001)},
    {"pand", ops::pand, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PAND), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00001228, 0x00001229, 0x00001228, 0x00001227)},
    {"pand", ops::pand, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PAND), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f787f00, 0x12340078, 0xff807f34, 0x80800000)},
    {"pand", ops::pand, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PAND), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff5678, 0x12340000, 0x12347fff, 0x80008000)},
    {"pand", ops::pand, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PAND), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x12345678, 0x12345678, 0x80000000, 0x80000000)},
    {"pand", ops::pand, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PAND), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pnor", ops::pnor, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PNOR), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"pnor", ops::pnor, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PNOR), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x21524001, 0x21524002, 0x21524001, 0x21524000)},
    {"pnor", ops::pnor, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PNOR), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x80800000, 0xa9802900, 0x00000000, 0x7f006d00)},
    {"pnor", ops::pnor, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PNOR), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x80008000, 0x00002987, 0x00000000, 0x7fff0000)},
    {"pnor", ops::pnor, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PNOR), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x80000000, 0x80000000, 0x00000000, 0x00000000)},
    {"pnor", ops::pnor, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PNOR), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"por", ops::por, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::POR), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"por", ops::por, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::POR), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadbffe, 0xdeadbffd, 0xdeadbffe, 0xdeadbfff)},
    {"por", ops::por, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::POR), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7fffff, 0x567fd6ff, 0xffffffff, 0x80ff92ff)},
    {"por", ops::por, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::POR), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff7fff, 0xffffd678, 0xffffffff, 0x8000ffff)},
    {"por", ops::por, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::POR), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fffffff, 0x7fffffff, 0xffffffff, 0xffffffff)},
    {"por", ops::por, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::POR), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psllvw", ops::psllvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSLLVW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"psllvw", ops::psllvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSLLVW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x02672000, 0x00000000, 0x099b8000)},
    {"psllvw", ops::psllvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSLLVW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psllvw", ops::psllvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSLLVW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00000000, 0x12345678, 0x00000000, 0x00000000)},
    {"psllvw", ops::psllvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSLLVW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psllvw", ops::psllvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSLLVW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0x00000000, 0x00000000)},
    {"psravw", ops::psravw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PSRAVW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psravw", ops::psravw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PSRAVW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psravw", ops::psravw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PSRAVW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00000000, 0x00000000, 0xffffffff, 0xffffffff)},
    {"psravw", ops::psravw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PSRAVW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00000000, 0x12345678, 0xffffffff, 0xffffffff)},
    {"psravw", ops::psravw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PSRAVW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0xffffffff, 0xffffffff)},
    {"psravw", ops::psravw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PSRAVW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0x00000000, 0x00000000)},
    {"psrlvw", ops::psrlvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSRLVW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x7fffffff, 0x00000000, 0x7fffffff)},
    {"psrlvw", ops::psrlvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSRLVW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00000000, 0x00000000, 0x00000000, 0x00000000)},
    {"psrlvw", ops::psrlvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSRLVW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x00000000, 0x00000000, 0x00000000, 0x00000001)},
    {"psrlvw", ops::psrlvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSRLVW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00000000, 0x12345678, 0x00000000, 0x00000001)},
    {"psrlvw", ops::psrlvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSRLVW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000001)},
    {"psrlvw", ops::psrlvw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PSRLVW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0x00000000, 0x00000000)},
    {"pxor", ops::pxor, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PXOR), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xfffffffe, 0xffffffff, 0xfffffffe)},
    {"pxor", ops::pxor, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PXOR), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadadd6, 0xdeadadd4, 0xdeadadd6, 0xdeadadd8)},
    {"pxor", ops::pxor, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PXOR), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x000780ff, 0x444bd687, 0x007f80cb, 0x007f92ff)},
    {"pxor", ops::pxor, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PXOR), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x00002987, 0xedcbd678, 0xedcb8000, 0x00007fff)},
    {"pxor", ops::pxor, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PXOR), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x6dcba987, 0x6dcba987, 0x7fffffff, 0x7fffffff)},
    {"pxor", ops::pxor, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PXOR), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pcpyld", ops::pcpyld, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PCPYLD), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0x00000000, 0x00000001)},
    {"pcpyld", ops::pcpyld, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PCPYLD), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00001338, 0x00001337, 0xdeadbeee, 0xdeadbeef)},
    {"pcpyld", ops::pcpyld, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PCPYLD), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffffffff, 0x80808080, 0xff807f34, 0x80ff127f)},
    {"pcpyld", ops::pcpyld, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PCPYLD), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffffffff, 0x80008000, 0x12347fff, 0x8000ffff)},
    {"pcpyld", ops::pcpyld, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PCPYLD), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffffffff, 0x80000000, 0x80000000, 0xffffffff)},
    {"pcpyld", ops::pcpyld, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PCPYLD), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff)},
    {"pcpyud", ops::pcpyud, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PCPYUD), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000001, 0xffffffff, 0xffffffff)},
    {"pcpyud", ops::pcpyud, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PCPYUD), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0xdeadbeec, 0xdeadbeed, 0x0000133a, 0x00001339)},
    {"pcpyud", ops::pcpyud, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PCPYUD), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f78ff80, 0x567f80ff, 0x7f7f7f7f, 0x12345678)},
    {"pcpyud", ops::pcpyud, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PCPYUD), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff5678, 0xffff8000, 0x7fff7fff, 0x12345678)},
    {"pcpyud", ops::pcpyud, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PCPYUD), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x12345678, 0x7fffffff, 0x7fffffff, 0x12345678)},
    {"pcpyud", ops::pcpyud, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PCPYUD), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff)},
    {"pextlb", ops::pextlb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xff00ff00, 0xff00ff00, 0xff00ff00, 0xff00ff01)},
    {"pextlb", ops::pextlb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00de00ad, 0x13be38ee, 0x00de00ad, 0x13be37ef)},
    {"pextlb", ops::pextlb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffffff80, 0xff7fff34, 0x808080ff, 0x8012807f)},
    {"pextlb", ops::pextlb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xff12ff34, 0xff7fffff, 0x80800000, 0x80ff00ff)},
    {"pextlb", ops::pextlb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xff80ff00, 0xff00ff00, 0x80ff00ff, 0x00ff00ff)},
    {"pextlb", ops::pextlb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7f80ff00, 0xff00ff00, 0x00ff00ff, 0x00ff00ff)},
    {"pextlh", ops::pextlh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffff0000, 0xffff0000, 0xffff0000, 0xffff0001)},
    {"pextlh", ops::pextlh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x0000dead, 0x1338beee, 0x0000dead, 0x1337beef)},
    {"pextlh", ops::pextlh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffffff80, 0xffff7f34, 0x808080ff, 0x8080127f)},
    {"pextlh", ops::pextlh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffff1234, 0xffff7fff, 0x80008000, 0x8000ffff)},
    {"pextlh", ops::pextlh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffff8000, 0xffff0000, 0x8000ffff, 0x0000ffff)},
    {"pextlh", ops::pextlh, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7fff8000, 0xffff0000, 0x0000ffff, 0x0000ffff)},
    {"pextlw", ops::pextlw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0x00000000, 0xffffffff, 0x00000001)},
    {"pextlw", ops::pextlw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00001338, 0xdeadbeee, 0x00001337, 0xdeadbeef)},
    {"pextlw", ops::pextlw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffffffff, 0xff807f34, 0x80808080, 0x80ff127f)},
    {"pextlw", ops::pextlw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffffffff, 0x12347fff, 0x80008000, 0x8000ffff)},
    {"pextlw", ops::pextlw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffffffff, 0x80000000, 0x80000000, 0xffffffff)},
    {"pextlw", ops::pextlw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PEXTLW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x7fffffff, 0x80000000, 0x00000000, 0xffffffff)},
    {"pextub", ops::pextub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xff00ff00, 0xff00ff00, 0xff00ff00, 0xff00ff01)},
    {"pextub", ops::pextub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00de00ad, 0x13be3aec, 0x00de00ad, 0x13be39ed)},
    {"pextub", ops::pextub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f7f78, 0x7fff7f80, 0x1256347f, 0x568078ff)},
    {"pextub", ops::pextub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7f7fffff, 0x7f56ff78, 0x12ff34ff, 0x56807800)},
    {"pextub", ops::pextub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7f12ff34, 0xff56ff78, 0x127f34ff, 0x56ff78ff)},
    {"pextub", ops::pextub, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x807f00ff, 0x00ff00ff, 0xff00ff00, 0xff00ff00)},
    {"pextuh", ops::pextuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffff0000, 0xffff0000, 0xffff0000, 0xffff0001)},
    {"pextuh", ops::pextuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x0000dead, 0x133abeec, 0x0000dead, 0x1339beed)},
    {"pextuh", ops::pextuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f7f78, 0x7f7fff80, 0x1234567f, 0x567880ff)},
    {"pextuh", ops::pextuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff7fff, 0x7fff5678, 0x1234ffff, 0x56788000)},
    {"pextuh", ops::pextuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fff1234, 0xffff5678, 0x12347fff, 0x5678ffff)},
    {"pextuh", ops::pextuh, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80007fff, 0x0000ffff, 0xffff0000, 0xffff0000)},
    {"pextuw", ops::pextuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0x00000000, 0xffffffff, 0x00000001)},
    {"pextuw", ops::pextuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x0000133a, 0xdeadbeec, 0x00001339, 0xdeadbeed)},
    {"pextuw", ops::pextuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f7f7f, 0x7f78ff80, 0x12345678, 0x567f80ff)},
    {"pextuw", ops::pextuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff7fff, 0x7fff5678, 0x12345678, 0xffff8000)},
    {"pextuw", ops::pextuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fffffff, 0x12345678, 0x12345678, 0x7fffffff)},
    {"pextuw", ops::pextuw, MMI(mm::MMI1, 3, 1, 2, mm::mmi1::PEXTUW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80000000, 0x7fffffff, 0xffffffff, 0x00000000)},
    {"pinteh", ops::pinteh, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PINTEH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffff0000, 0xffff0001, 0xffff0000, 0xffff0001)},
    {"pinteh", ops::pinteh, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PINTEH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x133abeec, 0x1339beed, 0x1338beee, 0x1337beef)},
    {"pinteh", ops::pinteh, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PINTEH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7fff80, 0x567880ff, 0xffff7f34, 0x8080127f)},
    {"pinteh", ops::pinteh, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PINTEH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff5678, 0x56788000, 0xffff7fff, 0x8000ffff)},
    {"pinteh", ops::pinteh, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PINTEH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffff5678, 0x5678ffff, 0xffff0000, 0x0000ffff)},
    {"pinteh", ops::pinteh, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PINTEH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x0000ffff, 0xffff0000, 0xffff0000, 0x0000ffff)},
    {"pinth", ops::pinth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PINTH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffff0000, 0xffff0000, 0xffff0000, 0xffff0001)},
    {"pinth", ops::pinth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PINTH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x0000dead, 0x133abeee, 0x0000dead, 0x1339beef)},
    {"pinth", ops::pinth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PINTH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7fff80, 0x7f7f7f34, 0x123480ff, 0x5678127f)},
    {"pinth", ops::pinth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PINTH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff1234, 0x7fff7fff, 0x12348000, 0x5678ffff)},
    {"pinth", ops::pinth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PINTH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x7fff8000, 0xffff0000, 0x1234ffff, 0x5678ffff)},
    {"pinth", ops::pinth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PINTH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x80008000, 0x00000000, 0xffffffff, 0xffffffff)},
    {"ppacb", ops::ppacb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACB), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0x00000001, 0x00000001)},
    {"ppacb", ops::ppacb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACB), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x003a0039, 0x00380037, 0xadecaded, 0xadeeadef)},
    {"ppacb", ops::ppacb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACB), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f3478, 0xffff8080, 0x78807fff, 0x8034ff7f)},
    {"ppacb", ops::ppacb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACB), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xffff3478, 0xffff0000, 0xff78ff00, 0x34ff00ff)},
    {"ppacb", ops::ppacb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACB), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffff3478, 0xffff0000, 0x3478ffff, 0x0000ffff)},
    {"ppacb", ops::ppacb, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACB), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x0000ffff, 0xffff0000, 0xffff0000, 0x0000ffff)},
    {"ppach", ops::ppach, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACH), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0x00000001, 0x00000001)},
    {"ppach", ops::ppach, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACH), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x133a1339, 0x13381337, 0xbeecbeed, 0xbeeebeef)},
    {"ppach", ops::ppach, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x7f7f5678, 0xffff8080, 0xff8080ff, 0x7f34127f)},
    {"ppach", ops::ppach, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x7fff5678, 0xffff8000, 0x56788000, 0x7fffffff)},
    {"ppach", ops::ppach, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffff5678, 0xffff0000, 0x5678ffff, 0x0000ffff)},
    {"ppach", ops::ppach, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACH), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0x0000ffff, 0xffff0000, 0xffff0000, 0x0000ffff)},
    {"ppacw", ops::ppacw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACW), "-1, 1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0xffffffff, 0xffffffff, 0x00000001, 0x00000001)},
    {"ppacw", ops::ppacw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACW), "C_GARBAGE1, C_GARBAGE2", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0xdeadbeec, 0xdeadbeed, 0xdeadbeee, 0xdeadbeef), W(0x00001339, 0x00001337, 0xdeadbeed, 0xdeadbeef)},
    {"ppacw", ops::ppacw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x12345678, 0x80808080, 0x567f80ff, 0x80ff127f)},
    {"ppacw", ops::ppacw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x12345678, 0x80008000, 0xffff8000, 0x8000ffff)},
    {"ppacw", ops::ppacw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x12345678, 0x80000000, 0x7fffffff, 0xffffffff)},
    {"ppacw", ops::ppacw, MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PPACW), "C_P_S32_E, C_P_S32_F", W(0x80000000, 0xffffffff, 0x7fffffff, 0x00000000), W(0x7fffffff, 0x00000000, 0x80000000, 0xffffffff), W(0xffffffff, 0x00000000, 0x00000000, 0xffffffff)},
};

// rd <- f(rt): arithmetic.expected (PABS*) and shuffle.expected
const UnRow kUn[] = {
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00010001, 0x00010001, 0x00010001, 0x00010001)},
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00010001, 0x00010001, 0x00010001, 0x00010001)},
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0x00010001, 0x00010001, 0x00010001, 0x00017fff)},
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337)},
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f7f7f, 0x12345678, 0x00010001, 0x7f807f80)},
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff7fff, 0x12345678, 0x00010001, 0x7fff7fff)},
    {"pabsh", ops::pabsh, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSH), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fff0001, 0x12345678, 0x00010001, 0x7fff0000)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000001, 0x00000001, 0x00000001, 0x00000001)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000001, 0x00000001, 0x00000001, 0x00000001)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0x00000001, 0x00000001, 0x00000001, 0x00008000)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f7f7f, 0x12345678, 0x00000001, 0x7f7f7f80)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff7fff, 0x12345678, 0x00000001, 0x7fff8000)},
    {"pabsw", ops::pabsw, MMI(mm::MMI1, 3, 0, 2, mm::mmi1::PABSW), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fffffff, 0x12345678, 0x00000001, 0x7fffffff)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffffffff, 0x80008000, 0x80008000)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x13391339, 0x13391339, 0x13371337, 0x13371337)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x56785678, 0x56785678, 0x80808080, 0x80808080)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x56785678, 0x56785678, 0x80008000, 0x80008000)},
    {"pcpyh", ops::pcpyh, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PCPYH), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x56785678, 0x56785678, 0x00000000, 0x00000000)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x00000000, 0x133a1339, 0x00000000, 0x13381337)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f1234, 0x7f7f5678, 0xffff8080, 0xffff8080)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff1234, 0x7fff5678, 0xffff8000, 0xffff8000)},
    {"pexch", ops::pexch, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCH), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fff1234, 0xffff5678, 0xffff8000, 0xffff0000)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001338, 0x00001339, 0x00001337)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f7f7f, 0xffffffff, 0x12345678, 0x80808080)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff7fff, 0xffffffff, 0x12345678, 0x80008000)},
    {"pexcw", ops::pexcw, MMI(mm::MMI3, 3, 0, 2, mm::mmi3::PEXCW), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fffffff, 0xffffffff, 0x12345678, 0x80000000)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffffffff, 0xffff8000, 0xffffffff)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x00001339, 0x0000133a, 0x00001337, 0x00001338)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f5678, 0x12347f7f, 0xffff8080, 0x8080ffff)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0x12347fff, 0xffff8000, 0x8000ffff)},
    {"pexeh", ops::pexeh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEH), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fff5678, 0x1234ffff, 0xffff0000, 0x8000ffff)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffff8000, 0xffffffff, 0xffffffff)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001337, 0x00001338, 0x00001339)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f7f7f, 0x80808080, 0xffffffff, 0x12345678)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff7fff, 0x80008000, 0xffffffff, 0x12345678)},
    {"pexew", ops::pexew, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PEXEW), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fffffff, 0x80000000, 0xffffffff, 0x12345678)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x80f8f8f8, 0x80f8f8f8, 0x80f8f8f8, 0x80f8f8f8)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x80f8f8f8, 0x80f8f8f8, 0x80f8f8f8, 0x80f8f8f8)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0x80f8f8f8, 0x80f8f8f8, 0x80f8f8f8, 0x80000000)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0020c8d0, 0x0020c8c8, 0x0020c8c0, 0x0020c8b8)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x00f8d8f8, 0x00a898c0, 0x80f8f8f8, 0x80002000)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x00f8f8f8, 0x00a898c0, 0x80f8f8f8, 0x80000000)},
    {"pext5", ops::pext5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PEXT5), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x80f8f8f8, 0x00a898c0, 0x80f8f8f8, 0x00000000)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x0000ffff, 0x0000ffff, 0x0000ffff, 0x0000ffff)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x0000ffff, 0x0000ffff, 0x0000ffff, 0x0000ffff)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0x0000ffff, 0x0000ffff, 0x0000ffff, 0x0000fe00)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x00000047, 0x00000047, 0x00000047, 0x00000046)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x00003def, 0x0000194f, 0x0000ffff, 0x0000c210)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x00007dff, 0x0000194f, 0x0000ffff, 0x00008200)},
    {"ppac5", ops::ppac5, MMI(mm::MMI0, 3, 0, 2, mm::mmi0::PPAC5), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x00007fff, 0x0000194f, 0x0000ffff, 0x00008000)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffffffff, 0x8000ffff, 0xffffffff)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x13390000, 0x133a0000, 0x13370000, 0x13380000)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x56781234, 0x7f7f7f7f, 0x80808080, 0xffffffff)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x56781234, 0x7fff7fff, 0x80008000, 0xffffffff)},
    {"prevh", ops::prevh, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PREVH), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x56781234, 0xffff7fff, 0x00008000, 0xffffffff)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0xffffffff, 0xffff8000, 0xffffffff, 0xffffffff)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001337, 0x00001339, 0x00001338)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f7f7f7f, 0x80808080, 0x12345678, 0xffffffff)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff7fff, 0x80008000, 0x12345678, 0xffffffff)},
    {"prot3w", ops::prot3w, MMI(mm::MMI2, 3, 0, 2, mm::mmi2::PROT3W), "C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x7fffffff, 0x80000000, 0x12345678, 0xffffffff)},
};

// packed immediate shifts: logic.expected
const ImmRow kImm[] = {
    {"psllh", ops::psllh, MMI(mm::PSLLH, 3, 0, 2, 15), "-1, 15", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 15, W(0x80008000, 0x80008000, 0x80008000, 0x80008000)},
    {"psllh", ops::psllh, MMI(mm::PSLLH, 3, 0, 2, 16), "-1, 16", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 16, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psllh", ops::psllh, MMI(mm::PSLLH, 3, 0, 2, 31), "-1, 31", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 31, W(0x80008000, 0x80008000, 0x80008000, 0x80008000)},
    {"psllh", ops::psllh, MMI(mm::PSLLH, 3, 0, 2, 3), "C_S16_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), 3, W(0xfff8fff8, 0xfff8fff8, 0xfff8fff8, 0xfff80000)},
    {"psllh", ops::psllh, MMI(mm::PSLLH, 3, 0, 2, 3), "C_S32_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0x80000000), 3, W(0xfff8fff8, 0xfff8fff8, 0xfff8fff8, 0x00000000)},
    {"psllh", ops::psllh, MMI(mm::PSLLH, 3, 0, 2, 5), "C_GARBAGE1, 5", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), 5, W(0x00006740, 0x00006720, 0x00006700, 0x000066e0)},
    {"psllw", ops::psllw, MMI(mm::PSLLW, 3, 0, 2, 15), "-1, 15", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 15, W(0xffff8000, 0xffff8000, 0xffff8000, 0xffff8000)},
    {"psllw", ops::psllw, MMI(mm::PSLLW, 3, 0, 2, 16), "-1, 16", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 16, W(0xffff0000, 0xffff0000, 0xffff0000, 0xffff0000)},
    {"psllw", ops::psllw, MMI(mm::PSLLW, 3, 0, 2, 31), "-1, 31", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 31, W(0x80000000, 0x80000000, 0x80000000, 0x80000000)},
    {"psllw", ops::psllw, MMI(mm::PSLLW, 3, 0, 2, 3), "C_S16_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), 3, W(0xfffffff8, 0xfffffff8, 0xfffffff8, 0xfffc0000)},
    {"psllw", ops::psllw, MMI(mm::PSLLW, 3, 0, 2, 3), "C_S32_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0x80000000), 3, W(0xfffffff8, 0xfffffff8, 0xfffffff8, 0x00000000)},
    {"psllw", ops::psllw, MMI(mm::PSLLW, 3, 0, 2, 5), "C_GARBAGE1, 5", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), 5, W(0x00026740, 0x00026720, 0x00026700, 0x000266e0)},
    {"psrah", ops::psrah, MMI(mm::PSRAH, 3, 0, 2, 15), "-1, 15", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 15, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psrah", ops::psrah, MMI(mm::PSRAH, 3, 0, 2, 16), "-1, 16", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 16, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psrah", ops::psrah, MMI(mm::PSRAH, 3, 0, 2, 31), "-1, 31", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 31, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psrah", ops::psrah, MMI(mm::PSRAH, 3, 0, 2, 3), "C_S16_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), 3, W(0xffffffff, 0xffffffff, 0xffffffff, 0xfffff000)},
    {"psrah", ops::psrah, MMI(mm::PSRAH, 3, 0, 2, 3), "C_S32_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0x80000000), 3, W(0xffffffff, 0xffffffff, 0xffffffff, 0xf0000000)},
    {"psrah", ops::psrah, MMI(mm::PSRAH, 3, 0, 2, 5), "C_GARBAGE1, 5", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), 5, W(0x00000099, 0x00000099, 0x00000099, 0x00000099)},
    {"psraw", ops::psraw, MMI(mm::PSRAW, 3, 0, 2, 15), "-1, 15", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 15, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psraw", ops::psraw, MMI(mm::PSRAW, 3, 0, 2, 16), "-1, 16", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 16, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psraw", ops::psraw, MMI(mm::PSRAW, 3, 0, 2, 31), "-1, 31", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 31, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psraw", ops::psraw, MMI(mm::PSRAW, 3, 0, 2, 3), "C_S16_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), 3, W(0xffffffff, 0xffffffff, 0xffffffff, 0xfffff000)},
    {"psraw", ops::psraw, MMI(mm::PSRAW, 3, 0, 2, 3), "C_S32_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0x80000000), 3, W(0xffffffff, 0xffffffff, 0xffffffff, 0xf0000000)},
    {"psraw", ops::psraw, MMI(mm::PSRAW, 3, 0, 2, 5), "C_GARBAGE1, 5", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), 5, W(0x00000099, 0x00000099, 0x00000099, 0x00000099)},
    {"psrlh", ops::psrlh, MMI(mm::PSRLH, 3, 0, 2, 15), "-1, 15", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 15, W(0x00010001, 0x00010001, 0x00010001, 0x00010001)},
    {"psrlh", ops::psrlh, MMI(mm::PSRLH, 3, 0, 2, 16), "-1, 16", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 16, W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)},
    {"psrlh", ops::psrlh, MMI(mm::PSRLH, 3, 0, 2, 31), "-1, 31", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 31, W(0x00010001, 0x00010001, 0x00010001, 0x00010001)},
    {"psrlh", ops::psrlh, MMI(mm::PSRLH, 3, 0, 2, 3), "C_S16_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), 3, W(0x1fff1fff, 0x1fff1fff, 0x1fff1fff, 0x1fff1000)},
    {"psrlh", ops::psrlh, MMI(mm::PSRLH, 3, 0, 2, 3), "C_S32_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0x80000000), 3, W(0x1fff1fff, 0x1fff1fff, 0x1fff1fff, 0x10000000)},
    {"psrlh", ops::psrlh, MMI(mm::PSRLH, 3, 0, 2, 5), "C_GARBAGE1, 5", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), 5, W(0x00000099, 0x00000099, 0x00000099, 0x00000099)},
    {"psrlw", ops::psrlw, MMI(mm::PSRLW, 3, 0, 2, 15), "-1, 15", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 15, W(0x0001ffff, 0x0001ffff, 0x0001ffff, 0x0001ffff)},
    {"psrlw", ops::psrlw, MMI(mm::PSRLW, 3, 0, 2, 16), "-1, 16", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 16, W(0x0000ffff, 0x0000ffff, 0x0000ffff, 0x0000ffff)},
    {"psrlw", ops::psrlw, MMI(mm::PSRLW, 3, 0, 2, 31), "-1, 31", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), 31, W(0x00000001, 0x00000001, 0x00000001, 0x00000001)},
    {"psrlw", ops::psrlw, MMI(mm::PSRLW, 3, 0, 2, 3), "C_S16_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), 3, W(0x1fffffff, 0x1fffffff, 0x1fffffff, 0x1ffff000)},
    {"psrlw", ops::psrlw, MMI(mm::PSRLW, 3, 0, 2, 3), "C_S32_MIN, 3", W(0xffffffff, 0xffffffff, 0xffffffff, 0x80000000), 3, W(0x1fffffff, 0x1fffffff, 0x1fffffff, 0x10000000)},
    {"psrlw", ops::psrlw, MMI(mm::PSRLW, 3, 0, 2, 5), "C_GARBAGE1, 5", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), 5, W(0x00000099, 0x00000099, 0x00000099, 0x00000099)},
};

// PLZCW: logic.expected (rd starts as 0x1337 in both halves or C_GARBAGE1)
const PlzRow kPlz[] = {
    {"-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00001337, 0x00000000, 0x00001337), W(0x00000000, 0x00001337, 0x0000001f, 0x0000001f)},
    {"-1", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00001337, 0x00000000, 0x00001337), W(0x00000000, 0x00001337, 0x0000001f, 0x0000001f)},
    {"C_S16_MIN", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffff8000), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x0000001f, 0x00000010)},
    {"C_GARBAGE1", W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x00000012, 0x00000012)},
    {"C_P_S8_A", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x0000001f, 0x00000000)},
    {"C_P_S16_A", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x0000001f, 0x00000000)},
    {"C_P_S32_A", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x0000133a, 0x00001339, 0x00001338, 0x00001337), W(0x0000133a, 0x00001339, 0x0000001f, 0x00000000)},
};

// PMULTW/PMULTUW/PMULTH/PHMADH/PHMSBH: muldiv.expected
const MulRow kMul[] = {
    {"phmadh", ops::phmadh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMADH), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000002, 0x00008000, 0x00000002, 0x00008000), D(0x0000000100000002ull, 0x0000000100000002ull), D(0x0000800000008000ull, 0x0000800000008000ull)},
    {"phmadh", ops::phmadh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMADH), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0x00000000, 0x0c4c00c0, 0x00000000, 0x0c4c00c0), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x062600600c4c00c0ull, 0x062600600c4c00c0ull)},
    {"phmadh", ops::phmadh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMADH), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0x00000002, 0x00000002, 0x40000000, 0x00000000), D(0x0000000100000002ull, 0x4000000040000000ull), D(0x0000000100000002ull, 0x0000000000000000ull)},
    {"phmadh", ops::phmadh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMADH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x3f3c0508, 0xdb40a154, 0xffff814c, 0x360abf00), D(0x3f7bc4883f3c0508ull, 0x00000080ffff814cull), D(0x06267fccdb40a154ull, 0x3f40ff80360abf00ull)},
    {"phmadh", ops::phmadh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMADH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x6b3aa989, 0xd4c3edcc, 0xffff6dcd, 0x40008000), D(0x3fff00016b3aa989ull, 0xffffedccffff6dcdull), D(0xffffedccd4c3edccull, 0x4000000040008000ull)},
    {"phmadh", ops::phmadh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMADH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x09199754, 0x09199754, 0x00008000, 0x00008000), D(0x0919edcc09199754ull, 0x0000800000008000ull), D(0x0919edcc09199754ull, 0x0000800000008000ull)},
    {"phmsbh", ops::phmsbh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMSBH), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00008000, 0x00000000, 0x00008000), D(0xfffffffe00000000ull, 0xfffffffe00000000ull), D(0xffff7fff00008000ull, 0xffff7fff00008000ull)},
    {"phmsbh", ops::phmsbh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMSBH), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0xffffffff00000000ull, 0xffffffff00000000ull), D(0xf9d9ff9f00000000ull, 0xf9d9ff9f00000000ull)},
    {"phmsbh", ops::phmsbh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMSBH), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0x00000000, 0x00000000, 0x40000000, 0x00000000), D(0xfffffffe00000000ull, 0xbfffffff40000000ull), D(0xfffffffe00000000ull, 0xffffffff00000000ull)},
    {"phmsbh", ops::phmsbh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMSBH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x3fbb8408, 0x310c5e44, 0x00007fb4, 0x48774000), D(0xc0843b773fbb8408ull, 0xffffff7f00007fb4ull), D(0xf9d98033310c5e44ull, 0xc0bf007f48774000ull)},
    {"phmsbh", ops::phmsbh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMSBH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x14c35679, 0x2b3bedcc, 0x00006dcb, 0x3fff8000), D(0xc000fffe14c35679ull, 0x0000123300006dcbull), D(0x000012332b3bedccull, 0xbfffffff3fff8000ull)},
    {"phmsbh", ops::phmsbh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PHMSBH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x091a4444, 0x091a4444, 0x00008000, 0x00008000), D(0xf6e61233091a4444ull, 0xffff7fff00008000ull), D(0xf6e61233091a4444ull, 0xffff7fff00008000ull)},
    {"pmulth", ops::pmulth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTH), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000001, 0x00000000, 0x00000001, 0x00000000), D(0x0000000100000001ull, 0x0000000100000001ull), D(0x0000800000000000ull, 0x0000800000000000ull)},
    {"pmulth", ops::pmulth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTH), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0x00000000, 0x06260060, 0x00000000, 0x06260060), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0626006006260060ull, 0x0626006006260060ull)},
    {"pmulth", ops::pmulth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTH), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0x00000001, 0x00000001, 0x00000000, 0x00000000), D(0x0000000100000001ull, 0x4000000000000000ull), D(0x0000000100000001ull, 0x0000000000000000ull)},
    {"pmulth", ops::pmulth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xffc04080, 0xd51a2188, 0xffff80cc, 0xf6c9bf80), D(0x3f7bc488ffc04080ull, 0x00000080ffff80ccull), D(0x06267fccd51a2188ull, 0x3f40ff80f6c9bf80ull)},
    {"pmulth", ops::pmulth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x2b3ba988, 0xd4c40000, 0xffff8001, 0x00008000), D(0x3fff00012b3ba988ull, 0xffffedccffff8001ull), D(0xffffedccd4c40000ull, 0x4000000000008000ull)},
    {"pmulth", ops::pmulth, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xffffa988, 0xffffa988, 0x00000000, 0x00000000), D(0x0919edccffffa988ull, 0x0000800000000000ull), D(0x0919edccffffa988ull, 0x0000800000000000ull)},
    {"pmultuw", ops::pmultuw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMULTUW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x7fffffff, 0x80000000, 0x7fffffff, 0x80000000), D(0x000000007fffffffull, 0x000000007fffffffull), D(0xffffffff80000000ull, 0xffffffff80000000ull)},
    {"pmultuw", ops::pmultuw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMULTUW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0x06260cac, 0x06e60060, 0x06260cac, 0x06e60060), D(0x0000000006260cacull, 0x0000000006260cacull), D(0x0000000006e60060ull, 0x0000000006e60060ull)},
    {"pmultuw", ops::pmultuw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMULTUW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xfffffffe, 0x00000001, 0x00000000, 0x00000000), D(0xfffffffffffffffeull, 0x0000000000000000ull), D(0x0000000000000001ull, 0x0000000000000000ull)},
    {"pmultuw", ops::pmultuw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMULTUW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x0626a62f, 0x82e62188, 0x40c04988, 0xc848bf80), D(0x000000000626a62full, 0x0000000040c04988ull), D(0xffffffff82e62188ull, 0xffffffffc848bf80ull)},
    {"pmultuw", ops::pmultuw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMULTUW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x12344d5d, 0xd4c40000, 0x4000bfff, 0xffff8000), D(0x0000000012344d5dull, 0x000000004000bfffull), D(0xffffffffd4c40000ull, 0xffffffffffff8000ull)},
    {"pmultuw", ops::pmultuw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMULTUW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x091a2b3b, 0xedcba988, 0x7fffffff, 0x80000000), D(0x00000000091a2b3bull, 0x000000007fffffffull), D(0xffffffffedcba988ull, 0xffffffff80000000ull)},
    {"pmultw", ops::pmultw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x80000000, 0x00000000, 0x80000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0xffffffff80000000ull, 0xffffffff80000000ull)},
    {"pmultw", ops::pmultw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0x06260cac, 0x06e60060, 0x06260cac, 0x06e60060), D(0x0000000006260cacull, 0x0000000006260cacull), D(0x0000000006e60060ull, 0x0000000006e60060ull)},
    {"pmultw", ops::pmultw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0x00000000, 0x00000001, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000001ull, 0x0000000000000000ull)},
    {"pmultw", ops::pmultw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0x0626a62f, 0x82e62188, 0x3f40b689, 0xc848bf80), D(0x000000000626a62full, 0x000000003f40b689ull), D(0xffffffff82e62188ull, 0xffffffffc848bf80ull)},
    {"pmultw", ops::pmultw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xfffff6e5, 0xd4c40000, 0x3fff4000, 0xffff8000), D(0xfffffffffffff6e5ull, 0x000000003fff4000ull), D(0xffffffffd4c40000ull, 0xffffffffffff8000ull)},
    {"pmultw", ops::pmultw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMULTW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0x091a2b3b, 0xedcba988, 0x00000000, 0x80000000), D(0x00000000091a2b3bull, 0x0000000000000000ull), D(0xffffffffedcba988ull, 0xffffffff80000000ull)},
};

// PMADDW/PMSUBW/PMADDUW/PMADDH/PMSUBH: muldiv.expected
const MacRow kMac[] = {
    {"pmaddh", ops::pmaddh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDH), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xabcdef02, 0xcdef0123, 0x89abcdf0, 0x9abcdef0), D(0x2345678aabcdef02ull, 0x0123456889abcdf0ull), D(0x456809abcdef0123ull, 0x1234d6789abcdef0ull)},
    {"pmaddh", ops::pmaddh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDH), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0xabcdef01, 0xd4150183, 0x89abcdef, 0xa0e2df50), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x4b8d8a0bd4150183ull, 0x185a56d8a0e2df50ull)},
    {"pmaddh", ops::pmaddh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDH), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xabcdef02, 0xcdef0124, 0x89abcdef, 0x9abcdef0), D(0x2345678aabcdef02ull, 0x4123456789abcdefull), D(0x456789accdef0124ull, 0x123456789abcdef0ull)},
    {"pmaddh", ops::pmaddh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xab8e2f81, 0xa30922ab, 0x89ab4ebb, 0x91869e70), D(0x62c12c11ab8e2f81ull, 0x012345e789ab4ebbull), D(0x4b8e0977a30922abull, 0x517555f891869e70ull)},
    {"pmaddh", ops::pmaddh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xd7099889, 0xa2b30123, 0x89ab4df0, 0x9abd5ef0), D(0x6344678ad7099889ull, 0x0123333389ab4df0ull), D(0x45677777a2b30123ull, 0x523456789abd5ef0ull)},
    {"pmaddh", ops::pmaddh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xabcd9889, 0xcdeeaaab, 0x89abcdef, 0x9abcdef0), D(0x2c5f5555abcd9889ull, 0x0123c56789abcdefull), D(0x4e817777cdeeaaabull, 0x1234d6789abcdef0ull)},
    {"pmadduw", ops::pmadduw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMADDUW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x2bcdef01, 0x4def0123, 0x09abcdef, 0x1abcdef0), D(0x000000002bcdef01ull, 0x0000000009abcdefull), D(0x000000004def0123ull, 0x000000001abcdef0ull)},
    {"pmadduw", ops::pmadduw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMADDUW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0xb1f3fbad, 0xd4d50183, 0x8fd1da9b, 0xa1a2df50), D(0xffffffffb1f3fbadull, 0xffffffff8fd1da9bull), D(0xffffffffd4d50183ull, 0xffffffffa1a2df50ull)},
    {"pmadduw", ops::pmadduw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMADDUW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xabcdeeff, 0xcdef0124, 0x89abcdef, 0x9abcdef0), D(0xffffffffabcdeeffull, 0xffffffff89abcdefull), D(0xffffffffcdef0124ull, 0xffffffff9abcdef0ull)},
    {"pmadduw", ops::pmadduw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMADDUW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xb1f49531, 0x50d522ab, 0xca6c1778, 0x63059e70), D(0xffffffffb1f49531ull, 0xffffffffca6c1778ull), D(0x0000000050d522abull, 0x0000000063059e70ull)},
    {"pmadduw", ops::pmadduw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMADDUW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xbe023c5f, 0xa2b30123, 0xc9ac8def, 0x9abc5ef0), D(0xffffffffbe023c5full, 0xffffffffc9ac8defull), D(0xffffffffa2b30123ull, 0xffffffff9abc5ef0ull)},
    {"pmadduw", ops::pmadduw, MMI(mm::MMI3, 3, 1, 2, mm::mmi3::PMADDUW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xb4e81a3d, 0xbbbaaaab, 0x09abcdef, 0x1abcdef0), D(0xffffffffb4e81a3dull, 0x0000000009abcdefull), D(0xffffffffbbbaaaabull, 0x000000001abcdef0ull)},
    {"pmaddw", ops::pmaddw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xabcdef02, 0x4def0123, 0x89abcdf0, 0x1abcdef0), D(0xffffffffabcdef02ull, 0xffffffff89abcdf0ull), D(0x000000004def0123ull, 0x000000001abcdef0ull)},
    {"pmaddw", ops::pmaddw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0xb1f3fbad, 0xd4d50183, 0x8fd1da9b, 0xa1a2df50), D(0xffffffffb1f3fbadull, 0xffffffff8fd1da9bull), D(0xffffffffd4d50183ull, 0xffffffffa1a2df50ull)},
    {"pmaddw", ops::pmaddw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xabcdef01, 0xcdef0124, 0x89abcdef, 0x9abcdef0), D(0xffffffffabcdef01ull, 0xffffffff89abcdefull), D(0xffffffffcdef0124ull, 0xffffffff9abcdef0ull)},
    {"pmaddw", ops::pmaddw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xb1f49531, 0x50d522ab, 0xc8ec8479, 0x63059e70), D(0xffffffffb1f49531ull, 0xffffffffc8ec8479ull), D(0x0000000050d522abull, 0x0000000063059e70ull)},
    {"pmaddw", ops::pmaddw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xabcde5e7, 0xa2b30123, 0xc9ab0df0, 0x9abc5ef0), D(0xffffffffabcde5e7ull, 0xffffffffc9ab0df0ull), D(0xffffffffa2b30123ull, 0xffffffff9abc5ef0ull)},
    {"pmaddw", ops::pmaddw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMADDW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xb4e81a3d, 0xbbbaaaab, 0x89abcdf0, 0x1abcdef0), D(0xffffffffb4e81a3dull, 0xffffffff89abcdf0ull), D(0xffffffffbbbaaaabull, 0x000000001abcdef0ull)},
    {"pmsubh", ops::pmsubh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBH), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xabcdef00, 0xcdef0123, 0x89abcdee, 0x9abcdef0), D(0x23456788abcdef00ull, 0x0123456689abcdeeull), D(0x456709abcdef0123ull, 0x1233d6789abcdef0ull)},
    {"pmsubh", ops::pmsubh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBH), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0xabcdef01, 0xc7c900c3, 0x89abcdef, 0x9496de90), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x3f41894bc7c900c3ull, 0x0c0e56189496de90ull)},
    {"pmsubh", ops::pmsubh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBH), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xabcdef00, 0xcdef0122, 0x89abcdef, 0x9abcdef0), D(0x23456788abcdef00ull, 0xc123456789abcdefull), D(0x456789aacdef0122ull, 0x123456789abcdef0ull)},
    {"pmsubh", ops::pmsubh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBH), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xac0dae81, 0xf8d4df9b, 0x89ac4d23, 0xa3f31f70), D(0xe3c9a301ac0dae81ull, 0x012344e789ac4d23ull), D(0x3f4109dff8d4df9bull, 0xd2f356f8a3f31f70ull)},
    {"pmsubh", ops::pmsubh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBH), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0x80924579, 0xf92b0123, 0x89ac4dee, 0x9abc5ef0), D(0xe346678880924579ull, 0x0123579b89ac4deeull), D(0x45679bdff92b0123ull, 0xd23456789abc5ef0ull)},
    {"pmsubh", ops::pmsubh, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBH), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xabce4579, 0xcdef579b, 0x89abcdef, 0x9abcdef0), D(0x1a2b79bdabce4579ull, 0x0122c56789abcdefull), D(0x3c4d9bdfcdef579bull, 0x1233d6789abcdef0ull)},
    {"pmsubw", ops::pmsubw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0xabcdef01, 0x4def0123, 0x89abcdef, 0x1abcdef0), D(0xffffffffabcdef01ull, 0xffffffff89abcdefull), D(0x000000004def0123ull, 0x000000001abcdef0ull)},
    {"pmsubw", ops::pmsubw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), W(0xa5a7e255, 0xc70900c3, 0x8385c143, 0x93d6de90), D(0xffffffffa5a7e255ull, 0xffffffff8385c143ull), D(0xffffffffc70900c3ull, 0xffffffff93d6de90ull)},
    {"pmsubw", ops::pmsubw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xabcdef01, 0xcdef0122, 0x89abcdef, 0x9abcdef0), D(0xffffffffabcdef01ull, 0xffffffff89abcdefull), D(0xffffffffcdef0122ull, 0xffffffff9abcdef0ull)},
    {"pmsubw", ops::pmsubw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), W(0xa5a748d2, 0x4b08df9b, 0x4a6b1765, 0xd2741f70), D(0xffffffffa5a748d2ull, 0x000000004a6b1765ull), D(0x000000004b08df9bull, 0xffffffffd2741f70ull)},
    {"pmsubw", ops::pmsubw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), W(0xabcdf81b, 0xf92b0123, 0x49ac8dee, 0x9abd5ef0), D(0xffffffffabcdf81bull, 0x0000000049ac8deeull), D(0xfffffffff92b0123ull, 0xffffffff9abd5ef0ull)},
    {"pmsubw", ops::pmsubw, MMI(mm::MMI2, 3, 1, 2, mm::mmi2::PMSUBW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), W(0xa2b3c3c5, 0xe023579b, 0x89abcdef, 0x1abcdef0), D(0xffffffffa2b3c3c5ull, 0xffffffff89abcdefull), D(0xffffffffe023579bull, 0x000000001abcdef0ull)},
};

// PDIVW/PDIVUW/PDIVBW: muldiv.expected
const DivRow kDiv[] = {
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "1, 0", W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000001ull, 0x0000000000000001ull), D(0xffffffffffffffffull, 0xffffffffffffffffull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "-1, 0", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0xffffffffffffffffull, 0xffffffffffffffffull), D(0x0000000100000001ull, 0x0000000100000001ull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000180000000ull, 0x0000000180000000ull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), D(0x0000000000003754ull, 0x0000000000003754ull), D(0x00000000000035e4ull, 0x00000000000035e4ull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0xffffffffffffffffull, 0x8000000000000000ull), D(0x0000000100000001ull, 0x00000001ffffffffull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), D(0x000008aa00000b6eull, 0xfffffffffffff755ull), D(0x0006e4ab0000fbf6ull, 0x00000000fff91b55ull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x80008001edcba988ull, 0x000000017fff8000ull)},
    {"pdivbw", ops::pdivbw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVBW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x80000001edcba988ull, 0x0000000180000000ull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "1, 0", W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000001ull, 0x0000000000000001ull), D(0xffffffffffffffffull, 0xffffffffffffffffull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "-1, 0", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0xffffffffffffffffull, 0xffffffffffffffffull), D(0xffffffffffffffffull, 0xffffffffffffffffull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0xffffffff80000000ull, 0xffffffff80000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), D(0x0000000012341234ull, 0x0000000012341234ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000001ull, 0xffffffffffffffffull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), D(0x0000000012345678ull, 0xffffffff80808080ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), D(0x0000000012345678ull, 0xffffffff80008000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pdivuw", ops::pdivuw, MMI(mm::MMI3, 0, 1, 2, mm::mmi3::PDIVUW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), D(0x0000000012345678ull, 0xffffffff80000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "1, 0", W(0x00000000, 0x00000001, 0x00000000, 0x00000001), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000001ull, 0x0000000000000001ull), D(0xffffffffffffffffull, 0xffffffffffffffffull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "-1, 0", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0xffffffffffffffffull, 0xffffffffffffffffull), D(0x0000000000000001ull, 0x0000000000000001ull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "-2147483648, -1", W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0xffffffff80000000ull, 0xffffffff80000000ull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "305402420, 1450727032", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), W(0x00000000, 0x56785678, 0x00000000, 0x56785678), D(0x0000000012341234ull, 0x0000000012341234ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "C_S64_MIN, C_S64_MIN", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000001ull, 0xffffffffffffffffull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "C_P_S8_A, C_P_S8_B", W(0x7f7f7f7f, 0x12345678, 0xffffffff, 0x80808080), W(0x7f78ff80, 0x567f80ff, 0xff807f34, 0x80ff127f), D(0x0000000012345678ull, 0xffffffffff816e01ull), D(0x0000000000000000ull, 0x0000000000000001ull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "C_P_S16_A, C_P_S16_B", W(0x7fff7fff, 0x12345678, 0xffffffff, 0x80008000), W(0x7fff5678, 0xffff8000, 0x12347fff, 0x8000ffff), D(0x0000000000005678ull, 0xffffffffffff8001ull), D(0xffffffffffffdb98ull, 0x0000000000000001ull)},
    {"pdivw", ops::pdivw, MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PDIVW), "C_P_S32_A, C_P_S32_B", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), W(0x12345678, 0x7fffffff, 0x80000000, 0xffffffff), D(0x0000000012345678ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0xffffffff80000000ull)},
};

// PMFHI/PMFLO/PMTHI/PMTLO/PMFHL.*/PMTHL.LW: muldiv.expected
const RhlRow kRhl[] = {
    {"pmfhi", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFHI), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x23456789, 0xabcdef01, 0x01234567, 0x89abcdef), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhi", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFHI), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmfhi", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFHI), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmfhi", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFHI), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x23456789, 0xabcdef01, 0x01234567, 0x89abcdef), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhi", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFHI), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x23456789, 0xabcdef01, 0x01234567, 0x89abcdef), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.lh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LH), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x6789ef01, 0x89ab0123, 0x4567cdef, 0x5678def0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.lh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LH), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmfhl.lh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LH), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0x0000abcd, 0x00000000, 0x00001234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmfhl.lh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LH), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x6789ef01, 0x89ab0123, 0x4567cdef, 0x5678def0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.lh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LH), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x6789ef01, 0x89ab0123, 0x4567cdef, 0x5678def0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.lw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LW), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xabcdef01, 0xcdef0123, 0x89abcdef, 0x9abcdef0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.lw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LW), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmfhl.lw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LW), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0xf000abcd, 0x00000000, 0x10001234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmfhl.lw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LW), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xabcdef01, 0xcdef0123, 0x89abcdef, 0x9abcdef0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.lw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LW), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xabcdef01, 0xcdef0123, 0x89abcdef, 0x9abcdef0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.sh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SH), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x7fff8000, 0x7fff8000, 0x7fff8000, 0x7fff8000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.sh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SH), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmfhl.sh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SH), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0x00008000, 0x00000000, 0x00007fff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmfhl.sh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SH), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x7fff8000, 0x7fff8000, 0x7fff8000, 0x7fff8000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.sh", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SH), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x7fff8000, 0x7fff8000, 0x7fff8000, 0x7fff8000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.slw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SLW), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.slw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SLW), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmfhl.slw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SLW), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0x7fffffff, 0x00000000, 0x10001234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmfhl.slw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SLW), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.slw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::SLW), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xffffffff, 0x80000000, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.uw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::UW), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x23456789, 0x456789ab, 0x01234567, 0x12345678), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.uw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::UW), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmfhl.uw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::UW), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmfhl.uw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::UW), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x23456789, 0x456789ab, 0x01234567, 0x12345678), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmfhl.uw", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::UW), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x23456789, 0x456789ab, 0x01234567, 0x12345678), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmflo", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFLO), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x456789ab, 0xcdef0123, 0x12345678, 0x9abcdef0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmflo", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFLO), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x00000000, 0x00000000, 0x00000000), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmflo", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFLO), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0x00000000, 0xf000abcd, 0x00000000, 0x10001234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmflo", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFLO), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x456789ab, 0xcdef0123, 0x12345678, 0x9abcdef0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmflo", MMI(mm::MMI2, 3, 0, 0, mm::mmi2::PMFLO), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x456789ab, 0xcdef0123, 0x12345678, 0x9abcdef0), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmthi", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTHI), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000012341234ull, 0x0000000012341234ull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmthi", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTHI), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000012341234ull, 0x0000000012341234ull), D(0x0000000000000000ull, 0x0000000000000000ull)},
    {"pmthi", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTHI), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0xffffffffffffffffull, 0xffffffffffffffffull), D(0x00000000f000abcdull, 0x0000000010001234ull)},
    {"pmthi", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTHI), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0xffffffffffffffffull, 0x8000000000000000ull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmthi", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTHI), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x7fffffff12345678ull, 0xffffffff80000000ull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull)},
    {"pmthl.lw", MMI(mm::PMTHL, 0, 3, 0, mm::pmfhl::LW), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x2345678900000000ull, 0x0123456700000000ull), D(0x456789ab12341234ull, 0x1234567812341234ull)},
    {"pmthl.lw", MMI(mm::PMTHL, 0, 3, 0, mm::pmfhl::LW), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000012341234ull, 0x0000000012341234ull)},
    {"pmthl.lw", MMI(mm::PMTHL, 0, 3, 0, mm::pmfhl::LW), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x00000000ffffffffull, 0x00000000ffffffffull), D(0x00000000ffffffffull, 0x00000000ffffffffull)},
    {"pmthl.lw", MMI(mm::PMTHL, 0, 3, 0, mm::pmfhl::LW), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789ffffffffull, 0x0123456780000000ull), D(0x456789abffffffffull, 0x1234567800000000ull)},
    {"pmthl.lw", MMI(mm::PMTHL, 0, 3, 0, mm::pmfhl::LW), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x234567897fffffffull, 0x01234567ffffffffull), D(0x456789ab12345678ull, 0x1234567880000000ull)},
    {"pmtlo", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTLO), "305402420 (C_HILO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x0000000012341234ull, 0x0000000012341234ull)},
    {"pmtlo", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTLO), "305402420 (C_HILO_ZERO)", W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000000000000ull, 0x0000000000000000ull), W(0x00000000, 0x12341234, 0x00000000, 0x12341234), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x0000000012341234ull, 0x0000000012341234ull)},
    {"pmtlo", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTLO), "-1 (C_HILO_PATTERN)", W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0x00000000f000abcdull, 0x0000000010001234ull), W(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff), D(0x0000000000000000ull, 0x0000000000000000ull), D(0xffffffffffffffffull, 0xffffffffffffffffull)},
    {"pmtlo", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTLO), "C_S64_MIN (C_HILO)", W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0xffffffff, 0xffffffff, 0x80000000, 0x00000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0xffffffffffffffffull, 0x8000000000000000ull)},
    {"pmtlo", MMI(mm::MMI3, 0, 3, 0, mm::mmi3::PMTLO), "C_P_S32_A (C_HILO)", W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x456789abcdef0123ull, 0x123456789abcdef0ull), W(0x7fffffff, 0x12345678, 0xffffffff, 0x80000000), D(0x23456789abcdef01ull, 0x0123456789abcdefull), D(0x7fffffff12345678ull, 0xffffffff80000000ull)},
};

// clang-format on

bool is_vshift(const std::string& op) { return op == "psllvw" || op == "psrlvw" || op == "psravw"; }

// ---- interpreter harness: $1/$2/$3 and HI/LO loaded whole, one instruction, then BREAK ----
struct Cpu {
    Ctx* ctx = ctx_create();
    Cpu() {
        ctx->pc = kBase;
        ps2::mmio_set_sio_sink([](const char*, std::size_t) {});
    }
    ~Cpu() {
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
    Cpu(const Cpu&) = delete;
    Cpu& operator=(const Cpu&) = delete;
    void load(std::initializer_list<u32> words) {
        u32 at = kBase;
        for (u32 w : words) {
            mem_write32(ctx, at, w);
            at += 4;
        }
    }
    /// Runs `words` + BREAK; checks the program ran to the BREAK.
    void run(std::initializer_list<u32> words) {
        load(words);
        mem_write32(ctx, kBase + u32(words.size()) * 4u, kBreak);
        const u64 steps = ps2::interp_run(ctx, 100);
        CHECK(steps == words.size() + 1);
        CHECK(ctx->exited);
        CHECK(ctx->exit_code == 251);
    }
};

// ---- emitter harness: lift `word; jr $ra; nop` and render it ----
Image make_image(u32 vaddr, const std::vector<u32>& words) {
    Image img;
    img.title = "mmi";
    Segment seg;
    seg.vaddr = vaddr;
    seg.flags = 5u;  // PF_R | PF_X
    for (const u32 w : words) {
        for (int i = 0; i < 4; ++i) seg.bytes.push_back(u8((w >> (8 * i)) & 0xFF));
    }
    seg.filesz = u32(seg.bytes.size());
    seg.memsz = seg.filesz;
    img.segments.push_back(std::move(seg));
    img.entry = vaddr;
    return img;
}
std::string emit_one(u32 word) {
    constexpr u32 kJrRa = 0x03E00008u;  // jr $ra
    const std::vector<u32> words = {word, kJrRa, 0u};
    const Image img = make_image(0x00300000u, words);
    ir::LiftInput in;
    in.entry = 0x00300000u;
    in.end = in.entry + u32(words.size()) * 4u;
    in.name = "mmi_fn";
    const ir::IrFunction fn = r5900::lift(img, in, ir::LiftOptions{});
    REQUIRE(fn.liftable);
    return emit::emit_function_text(fn);
}
bool has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }
std::string helper_name(std::string op) {
    for (char& c : op) {
        if (c == '.') c = '_';
    }
    return op;
}

}  // namespace

// =========================================================================== hardware vectors

TEST_CASE("mmi: every op has at least three hardware vectors") {
    std::set<std::string> ops_seen;
    std::vector<std::string> all;
    auto add = [&](const char* op) { all.push_back(op); ops_seen.insert(op); };
    for (const BinRow& r : kBin) add(r.op);
    for (const UnRow& r : kUn) add(r.op);
    for (const ImmRow& r : kImm) add(r.op);
    for (const PlzRow& r : kPlz) { (void)r; add("plzcw"); }
    for (const MulRow& r : kMul) add(r.op);
    for (const MacRow& r : kMac) add(r.op);
    for (const DivRow& r : kDiv) add(r.op);
    for (const RhlRow& r : kRhl) add(r.op);
    // 90 ops from the tables + QFSRV (its own funnel.expected test below) = the 91 MMI ops:
    // MMI0 25, MMI1 18 (incl. QFSRV), MMI2 22, MMI3 13, PLZCW, PMFHL x5, PMTHL.LW, 6 shifts.
    CHECK(ops_seen.size() == 90);
    for (const std::string& op : ops_seen) {
        std::size_t n = 0;
        for (const std::string& a : all) n += a == op ? 1 : 0;
        INFO("op: ", op);
        CHECK(n >= 3);
    }
}

TEST_CASE("mmi: hardware vectors through the ops helpers") {
    for (const BinRow& r : kBin) {
        INFO(r.op, " ", r.label);
        CHECK128(r.fn(r.a, r.b), r.want);
    }
    for (const UnRow& r : kUn) {
        INFO(r.op, " ", r.label);
        CHECK128(r.fn(r.a), r.want);
    }
    for (const ImmRow& r : kImm) {
        INFO(r.op, " ", r.label);
        CHECK128(r.fn(r.a, r.sa), r.want);
    }
    for (const PlzRow& r : kPlz) {
        INFO("plzcw ", r.label);
        CHECK(ops::plzcw(r.a.d[0]) == r.want.d[0]);
        CHECK(r.want.d[1] == r.rd0.d[1]);  // hardware kept rd's upper half
    }
    for (const MulRow& r : kMul) {
        INFO(r.op, " ", r.label);
        const ops::MulHiLo128 m = r.fn(r.a, r.b);
        CHECK128(m.rd, r.rd);
        CHECK128(m.hi, r.hi);
        CHECK128(m.lo, r.lo);
    }
    for (const MacRow& r : kMac) {
        INFO(r.op, " ", r.label);
        const ops::MulHiLo128 m = r.fn(kHiIn, kLoIn, r.a, r.b);
        CHECK128(m.rd, r.rd);
        CHECK128(m.hi, r.hi);
        CHECK128(m.lo, r.lo);
    }
    for (const DivRow& r : kDiv) {
        INFO(r.op, " ", r.label);
        const ops::HiLo128 m = r.fn(r.a, r.b);
        CHECK128(m.hi, r.hi);
        CHECK128(m.lo, r.lo);
    }
    for (const RhlRow& r : kRhl) {
        INFO(r.op, " ", r.label);
        const std::string op = r.op;
        if (op == "pmfhl.lw") CHECK128(ops::pmfhl_lw(r.hi_in, r.lo_in), r.rd);
        if (op == "pmfhl.uw") CHECK128(ops::pmfhl_uw(r.hi_in, r.lo_in), r.rd);
        if (op == "pmfhl.slw") CHECK128(ops::pmfhl_slw(r.hi_in, r.lo_in), r.rd);
        if (op == "pmfhl.lh") CHECK128(ops::pmfhl_lh(r.hi_in, r.lo_in), r.rd);
        if (op == "pmfhl.sh") CHECK128(ops::pmfhl_sh(r.hi_in, r.lo_in), r.rd);
        if (op == "pmthl.lw") {
            const ops::HiLo128 m = ops::pmthl_lw(r.hi_in, r.lo_in, r.d);
            CHECK128(m.hi, r.hi);
            CHECK128(m.lo, r.lo);
        }
    }
}

TEST_CASE("mmi: hardware vectors through the interpreter (whole rd, HI and LO)") {
    for (const BinRow& r : kBin) {
        INFO(r.op, " ", r.label);
        Cpu c;
        // $1 = rs, $2 = rt; the variable shifts take (rt, rs) in assembler order.
        c.ctx->gpr[is_vshift(r.op) ? 2 : 1] = r.a;
        c.ctx->gpr[is_vshift(r.op) ? 1 : 2] = r.b;
        c.ctx->gpr[3] = W(0x0000133a, 0x00001339, 0x00001338, 0x00001337);
        c.run({r.word});
        CHECK128(c.ctx->gpr[3], r.want);
    }
    for (const UnRow& r : kUn) {
        INFO(r.op, " ", r.label);
        Cpu c;
        c.ctx->gpr[2] = r.a;
        c.run({r.word});
        CHECK128(c.ctx->gpr[3], r.want);
    }
    for (const ImmRow& r : kImm) {
        INFO(r.op, " ", r.label);
        Cpu c;
        c.ctx->gpr[2] = r.a;
        c.run({r.word});
        CHECK128(c.ctx->gpr[3], r.want);
    }
    for (const PlzRow& r : kPlz) {
        INFO("plzcw ", r.label);
        Cpu c;
        c.ctx->gpr[1] = r.a;
        c.ctx->gpr[3] = r.rd0;
        c.run({MMI(mm::PLZCW, 3, 1, 0)});
        CHECK128(c.ctx->gpr[3], r.want);
    }
    for (const MulRow& r : kMul) {
        INFO(r.op, " ", r.label);
        Cpu c;
        c.ctx->gpr[1] = r.a;
        c.ctx->gpr[2] = r.b;
        c.ctx->hi = kHiIn;
        c.ctx->lo = kLoIn;
        c.run({r.word});
        CHECK128(c.ctx->gpr[3], r.rd);
        CHECK128(c.ctx->hi, r.hi);
        CHECK128(c.ctx->lo, r.lo);
    }
    for (const MacRow& r : kMac) {
        INFO(r.op, " ", r.label);
        Cpu c;
        c.ctx->gpr[1] = r.a;
        c.ctx->gpr[2] = r.b;
        c.ctx->hi = kHiIn;
        c.ctx->lo = kLoIn;
        c.run({r.word});
        CHECK128(c.ctx->gpr[3], r.rd);
        CHECK128(c.ctx->hi, r.hi);
        CHECK128(c.ctx->lo, r.lo);
    }
    for (const DivRow& r : kDiv) {
        INFO(r.op, " ", r.label);
        Cpu c;
        c.ctx->gpr[1] = r.a;
        c.ctx->gpr[2] = r.b;
        c.ctx->hi = kHiIn;
        c.ctx->lo = kLoIn;
        c.run({r.word});
        CHECK128(c.ctx->hi, r.hi);
        CHECK128(c.ctx->lo, r.lo);
    }
    for (const RhlRow& r : kRhl) {
        INFO(r.op, " ", r.label);
        Cpu c;
        c.ctx->gpr[3] = r.d;
        c.ctx->hi = r.hi_in;
        c.ctx->lo = r.lo_in;
        c.run({r.word});
        CHECK128(c.ctx->gpr[3], r.rd);
        CHECK128(c.ctx->hi, r.hi);
        CHECK128(c.ctx->lo, r.lo);
    }
}

// ================================================================== emitter parity (text)

TEST_CASE("mmi: the emitter calls the interpreter's helper with the same operands, in order") {
    // interp.cpp passes, for every op: rd <- ops::f(rs, rt) (variable shifts: (rt, rs)),
    // ops::f(rt) for the one-source ops, ops::f(rt, sa) for the immediate shifts, and
    // (ctx->hi, ctx->lo, rs, rt) for the accumulating multiplies. The emitted C++ must be the
    // same call on the same registers ($1 = rs, $2 = rt, $3 = rd) with the result assigned whole.
    std::set<std::string> done;
    for (const BinRow& r : kBin) {
        if (!done.insert(r.op).second) continue;
        INFO(r.op);
        const std::string text = emit_one(r.word);
        const std::string args = is_vshift(r.op) ? "(ctx->gpr[2], ctx->gpr[1])" : "(ctx->gpr[1], ctx->gpr[2])";
        CHECK(has(text, "ctx->gpr[3] = ops::" + std::string(r.op) + args + ";"));
        CHECK(!has(text, "RECOMP_RETURN_TO(ctx, 0x00300000u)"));  // translated, not handed over
    }
    for (const UnRow& r : kUn) {
        if (!done.insert(r.op).second) continue;
        INFO(r.op);
        CHECK(has(emit_one(r.word), "ctx->gpr[3] = ops::" + std::string(r.op) + "(ctx->gpr[2]);"));
    }
    for (const ImmRow& r : kImm) {
        INFO(r.op, " ", r.sa);
        CHECK(has(emit_one(r.word), "ctx->gpr[3] = ops::" + std::string(r.op) + "(ctx->gpr[2], " + std::to_string(r.sa) + "u);"));
    }
    CHECK(has(emit_one(MMI(mm::PLZCW, 3, 1, 0)), "ctx->gpr[3].d[0] = ops::plzcw(ctx->gpr[1].d[0]);"));
    for (const MulRow& r : kMul) {
        if (!done.insert(r.op).second) continue;
        INFO(r.op);
        const std::string text = emit_one(r.word);
        CHECK(has(text, "const ops::MulHiLo128 m = ops::" + std::string(r.op) + "(ctx->gpr[1], ctx->gpr[2]);"));
        CHECK(has(text, "ctx->lo = m.lo;"));
        CHECK(has(text, "ctx->hi = m.hi;"));
        CHECK(has(text, "ctx->gpr[3] = m.rd;"));
    }
    for (const MacRow& r : kMac) {
        if (!done.insert(r.op).second) continue;
        INFO(r.op);
        const std::string text = emit_one(r.word);
        CHECK(has(text, "const ops::MulHiLo128 m = ops::" + std::string(r.op) +
                            "(ctx->hi, ctx->lo, ctx->gpr[1], ctx->gpr[2]);"));
        CHECK(has(text, "ctx->lo = m.lo;"));
        CHECK(has(text, "ctx->hi = m.hi;"));
        CHECK(has(text, "ctx->gpr[3] = m.rd;"));
    }
    for (const DivRow& r : kDiv) {
        if (!done.insert(r.op).second) continue;
        INFO(r.op);
        const std::string text = emit_one(r.word);
        CHECK(has(text, "const ops::HiLo128 m = ops::" + std::string(r.op) + "(ctx->gpr[1], ctx->gpr[2]);"));
        CHECK(has(text, "ctx->lo = m.lo;"));
        CHECK(has(text, "ctx->hi = m.hi;"));
    }
    for (const RhlRow& r : kRhl) {
        if (!done.insert(r.op).second) continue;
        INFO(r.op);
        const std::string op = r.op;
        const std::string text = emit_one(r.word);
        if (op == "pmfhi") CHECK(has(text, "ctx->gpr[3] = ctx->hi;"));
        if (op == "pmflo") CHECK(has(text, "ctx->gpr[3] = ctx->lo;"));
        if (op == "pmthi") CHECK(has(text, "ctx->hi = ctx->gpr[3];"));
        if (op == "pmtlo") CHECK(has(text, "ctx->lo = ctx->gpr[3];"));
        if (op.rfind("pmfhl.", 0) == 0) CHECK(has(text, "ctx->gpr[3] = ops::" + helper_name(op) + "(ctx->hi, ctx->lo);"));
        if (op == "pmthl.lw") {
            CHECK(has(text, "const ops::HiLo128 m = ops::pmthl_lw(ctx->hi, ctx->lo, ctx->gpr[3]);"));
            CHECK(has(text, "ctx->lo = m.lo;"));
            CHECK(has(text, "ctx->hi = m.hi;"));
        }
    }
    CHECK(has(emit_one(MMI(mm::MMI1, 3, 1, 2, mm::mmi1::QFSRV)), "ctx->gpr[3] = ops::qfsrv(ctx->gpr[1], ctx->gpr[2], ctx->sa);"));
    CHECK(done.size() == 83);  // every table op except the 6 shifts (checked per row) and PLZCW
    // $zero destination: the write is dropped, HI/LO are still assigned.
    const std::string z = emit_one(MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PMULTW));
    CHECK(has(z, "// write to $zero dropped"));
    CHECK(has(z, "ctx->hi = m.hi;"));
    CHECK(!has(z, "ctx->gpr[0] ="));
}

// ============================================================ hand-derived vectors (edges)

TEST_CASE("mmi: saturating add/sub clamp to the signed/unsigned lane range") {
    // Words: 0x7FFFFFFF + 1 -> 0x7FFFFFFF; 0x80000000 + -1 -> 0x80000000; 5 + 6 = 11 (no clamp);
    // -3 + 1 = -2.
    const u128 a = W(0xFFFFFFFDu, 5u, 0x80000000u, 0x7FFFFFFFu);
    const u128 b = W(1u, 6u, 0xFFFFFFFFu, 1u);
    CHECK128(ops::paddsw(a, b), W(0xFFFFFFFEu, 11u, 0x80000000u, 0x7FFFFFFFu));
    // 0x80000000 - 1 -> 0x80000000; 0x7FFFFFFF - (-1) -> 0x7FFFFFFF.
    CHECK128(ops::psubsw(W(0, 0, 0x7FFFFFFFu, 0x80000000u), W(0, 0, 0xFFFFFFFFu, 1u)),
             W(0, 0, 0x7FFFFFFFu, 0x80000000u));
    // Halfwords: 0x7FFF + 0x0001 -> 0x7FFF, 0x8000 + 0xFFFF -> 0x8000, 0x0100 + 0x0023 = 0x0123.
    CHECK128(ops::paddsh(W(0, 0x00000100u, 0, 0x80007FFFu), W(0, 0x00000023u, 0, 0xFFFF0001u)),
             W(0, 0x00000123u, 0, 0x80007FFFu));
    // Bytes: 0x7F + 0x01 -> 0x7F, 0x80 - 0x01 -> 0x80.
    CHECK(ops::paddsb(W(0, 0, 0, 0x7Fu), W(0, 0, 0, 0x01u)).b[0] == 0x7F);
    CHECK(ops::psubsb(W(0, 0, 0, 0x80u), W(0, 0, 0, 0x01u)).b[0] == 0x80);
    // Unsigned: 0xFFFFFFFF + 1 -> 0xFFFFFFFF, 1 - 2 -> 0, 0xFFFF + 1 -> 0xFFFF, 0xFF + 1 -> 0xFF.
    CHECK(ops::padduw(W(0, 0, 0, 0xFFFFFFFFu), W(0, 0, 0, 1u)).w[0] == 0xFFFFFFFFu);
    CHECK(ops::psubuw(W(0, 0, 0, 1u), W(0, 0, 0, 2u)).w[0] == 0u);
    CHECK(ops::padduh(W(0, 0, 0, 0xFFFFu), W(0, 0, 0, 1u)).h[0] == 0xFFFFu);
    CHECK(ops::psubuh(W(0, 0, 0, 1u), W(0, 0, 0, 2u)).h[0] == 0u);
    CHECK(ops::paddub(W(0, 0, 0, 0xFFu), W(0, 0, 0, 1u)).b[0] == 0xFFu);
    CHECK(ops::psubub(W(0, 0, 0, 1u), W(0, 0, 0, 2u)).b[0] == 0u);
}

TEST_CASE("mmi: PABSW/PABSH of the most negative lane saturate to the most positive") {
    CHECK128(ops::pabsw(W(0x80000000u, 0xFFFFFFFFu, 5u, 0x80000001u)), W(0x7FFFFFFFu, 1u, 5u, 0x7FFFFFFFu));
    CHECK128(ops::pabsh(W(0x80008001u, 0xFFFF0005u, 0, 0x7FFF8000u)), W(0x7FFF7FFFu, 0x00010005u, 0, 0x7FFF7FFFu));
}

TEST_CASE("mmi: PCGT/PCEQ produce all-ones or all-zero lanes (signed compare for PCGT)") {
    // 1 > -1 (signed) is true even though 0x00000001 < 0xFFFFFFFF unsigned.
    CHECK128(ops::pcgtw(W(1u, 0, 0x80000000u, 7u), W(0xFFFFFFFFu, 0, 0x7FFFFFFFu, 7u)), W(0xFFFFFFFFu, 0, 0, 0));
    CHECK128(ops::pcgth(W(0, 0, 0, 0x00018000u), W(0, 0, 0, 0xFFFF7FFFu)), W(0, 0, 0, 0xFFFF0000u));
    CHECK128(ops::pcgtb(W(0, 0, 0, 0x0180u), W(0, 0, 0, 0xFF7Fu)), W(0, 0, 0, 0xFF00u));
    CHECK128(ops::pceqw(W(1, 2, 3, 4), W(1, 0, 3, 0)), W(0xFFFFFFFFu, 0, 0xFFFFFFFFu, 0));
    CHECK128(ops::pceqh(W(0, 0, 0, 0x12345678u), W(0, 0, 0, 0x12340000u)), W(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFF0000u));
    CHECK128(ops::pceqb(W(0, 0, 0, 0xAABBCCDDu), W(0, 0, 0, 0xAA00CC00u)), W(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFF00FF00u));
}

TEST_CASE("mmi: PEXT/PPAC/PINT/PCPY lane orders (rs = S, rt = T, distinct lane values)") {
    const u128 s = W(0x53335332u, 0x53315330u, 0x53275326u, 0x53255324u);  // "S" lanes
    const u128 t = W(0x74337432u, 0x74317430u, 0x74277426u, 0x74257424u);  // "T" lanes
    // Word lanes: s.w = {S0, S1, S2, S3} = {0x53255324, 0x53275326, 0x53315330, 0x53335332}.
    CHECK128(ops::pextlw(s, t), W(0x53275326u, 0x74277426u, 0x53255324u, 0x74257424u));  // {T0,S0,T1,S1}
    CHECK128(ops::pextuw(s, t), W(0x53335332u, 0x74337432u, 0x53315330u, 0x74317430u));  // {T2,S2,T3,S3}
    CHECK128(ops::ppacw(s, t), W(0x53315330u, 0x53255324u, 0x74317430u, 0x74257424u));   // {T0,T2,S0,S2}
    CHECK128(ops::pcpyld(s, t), W(0x53275326u, 0x53255324u, 0x74277426u, 0x74257424u));  // {T.d0, S.d0}
    CHECK128(ops::pcpyud(s, t), W(0x74337432u, 0x74317430u, 0x53335332u, 0x53315330u));  // {S.d1, T.d1}
    // Halfword lanes h[i]: S = 5324,5325,5326,5327,5330,5331,5332,5333 (T likewise with 74..).
    CHECK128(ops::pextlh(s, t), W(0x53277427u, 0x53267426u, 0x53257425u, 0x53247424u));
    CHECK128(ops::pextuh(s, t), W(0x53337433u, 0x53327432u, 0x53317431u, 0x53307430u));
    CHECK128(ops::ppach(s, t), W(0x53325330u, 0x53265324u, 0x74327430u, 0x74267424u));
    CHECK128(ops::pinth(s, t), W(0x53337427u, 0x53327426u, 0x53317425u, 0x53307424u));
    CHECK128(ops::pinteh(s, t), W(0x53327432u, 0x53307430u, 0x53267426u, 0x53247424u));
    // Bytes, with rs.b[i] = 0x10 + i and rt.b[i] = 0x20 + i:
    const u128 sb = W(0x1F1E1D1Cu, 0x1B1A1918u, 0x17161514u, 0x13121110u);
    const u128 tb = W(0x2F2E2D2Cu, 0x2B2A2928u, 0x27262524u, 0x23222120u);
    // PEXTLB: b[2i] = rt.b[i], b[2i+1] = rs.b[i] -> 20 10 21 11 22 12 ... 27 17.
    CHECK128(ops::pextlb(sb, tb), W(0x17271626u, 0x15251424u, 0x13231222u, 0x11211020u));
    // PEXTUB: the same from bytes 8..15 -> 28 18 29 19 ... 2F 1F.
    CHECK128(ops::pextub(sb, tb), W(0x1F2F1E2Eu, 0x1D2D1C2Cu, 0x1B2B1A2Au, 0x19291828u));
    // PPACB: b[i] = rt.b[2i], b[8+i] = rs.b[2i] -> 20 22 ... 2E 10 12 ... 1E.
    CHECK128(ops::ppacb(sb, tb), W(0x1E1C1A18u, 0x16141210u, 0x2E2C2A28u, 0x26242220u));
}

TEST_CASE("mmi: one-source permutes (PEXEH PEXCH PREVH PEXEW PEXCW PROT3W PCPYH)") {
    const u128 t = W(0x00070006u, 0x00050004u, 0x00030002u, 0x00010000u);  // h[i] = i
    CHECK128(ops::pexeh(t), W(0x00070004u, 0x00050006u, 0x00030000u, 0x00010002u));   // {2,1,0,3 | 6,5,4,7}
    CHECK128(ops::pexch(t), W(0x00070005u, 0x00060004u, 0x00030001u, 0x00020000u));   // {0,2,1,3 | 4,6,5,7}
    CHECK128(ops::prevh(t), W(0x00040005u, 0x00060007u, 0x00000001u, 0x00020003u));   // {3,2,1,0 | 7,6,5,4}
    CHECK128(ops::pcpyh(t), W(0x00040004u, 0x00040004u, 0x00000000u, 0x00000000u));   // h0 x4 | h4 x4
    const u128 w = W(3u, 2u, 1u, 0u);  // w[i] = i
    CHECK128(ops::pexew(w), W(3u, 0u, 1u, 2u));   // {2,1,0,3}
    CHECK128(ops::pexcw(w), W(3u, 1u, 2u, 0u));   // {0,2,1,3}
    CHECK128(ops::prot3w(w), W(3u, 0u, 2u, 1u));  // {1,2,0,3}
}

TEST_CASE("mmi: PEXT5/PPAC5 1:5:5:5 <-> 8:8:8:8") {
    // 0xFFFF = a1 b31 g31 r31 -> 0x80F8F8F8; 0x0421 = a0 b1 g1 r1 -> 0x00080808; bits 31..16 of
    // the source are ignored.
    CHECK128(ops::pext5(W(0, 0x12340421u, 0, 0xABCDFFFFu)), W(0, 0x00080808u, 0, 0x80F8F8F8u));
    // PPAC5: the low 3 bits of each byte and bits 30..24 are dropped; bit 31 is alpha.
    CHECK128(ops::ppac5(W(0, 0x7F0F0F0Fu, 0, 0x80F8F8F8u)), W(0, 0x0421u, 0, 0xFFFFu));
}

TEST_CASE("mmi: word multiplies use lanes 0 and 2 and fill HI/LO lanes d[0] and d[1]") {
    // rs.w = {3, 99, 0x10000, 99}, rt.w = {-2, 99, 0x10000, 99}: lane 0 -> -6, lane 2 -> 2^32.
    const u128 a = W(99u, 0x10000u, 99u, 3u);
    const u128 b = W(99u, 0x10000u, 99u, 0xFFFFFFFEu);
    const ops::MulHiLo128 m = ops::pmultw(a, b);
    CHECK128(m.rd, D(0x0000000100000000ull, 0xFFFFFFFFFFFFFFFAull));  // rd.d[k] = 64-bit product
    CHECK128(m.lo, D(0x0000000000000000ull, 0xFFFFFFFFFFFFFFFAull));  // low words, sign-extended
    CHECK128(m.hi, D(0x0000000000000001ull, 0xFFFFFFFFFFFFFFFFull));  // high words, sign-extended
    // PMULTUW: 0xFFFFFFFF * 0xFFFFFFFF = 0xFFFFFFFE00000001 -> LO = sext(1), HI = sext(0xFFFFFFFE).
    const ops::MulHiLo128 u = ops::pmultuw(W(0, 0, 0, 0xFFFFFFFFu), W(0, 0, 0, 0xFFFFFFFFu));
    CHECK(u.rd.d[0] == 0xFFFFFFFE00000001ull);
    CHECK(u.lo.d[0] == 1u);
    CHECK(u.hi.d[0] == 0xFFFFFFFFFFFFFFFEull);
    // PMADDW accumulates into HI.w[k]:LO.w[k]: (1:0xFFFFFFFF) + 1*1 = 0x200000000.
    const ops::MulHiLo128 acc = ops::pmaddw(D(0, 1u), D(0, 0xFFFFFFFFu), W(0, 0, 0, 1u), W(0, 0, 0, 1u));
    CHECK(acc.rd.d[0] == 0x0000000200000000ull);
    CHECK(acc.lo.d[0] == 0u);
    CHECK(acc.hi.d[0] == 2u);
    // PMSUBW: 0 - 2*3 = -6.
    const ops::MulHiLo128 sub = ops::pmsubw(D(0, 0), D(0, 0), W(0, 0, 0, 2u), W(0, 0, 0, 3u));
    CHECK(sub.rd.d[0] == 0xFFFFFFFFFFFFFFFAull);
}

TEST_CASE("mmi: halfword multiplies place products LO={p0,p1,p4,p5} HI={p2,p3,p6,p7}") {
    // rs.h[i] = i + 1, rt.h[i] = 2 -> p[i] = 2(i+1) = 2,4,6,8,10,12,14,16.
    const u128 a = W(0x00080007u, 0x00060005u, 0x00040003u, 0x00020001u);
    const u128 b = W(0x00020002u, 0x00020002u, 0x00020002u, 0x00020002u);
    const ops::MulHiLo128 m = ops::pmulth(a, b);
    CHECK128(m.lo, W(12u, 10u, 4u, 2u));
    CHECK128(m.hi, W(16u, 14u, 8u, 6u));
    CHECK128(m.rd, W(14u, 10u, 6u, 2u));
    // PHMADH: s = {2+4, 6+8, 10+12, 14+16} = {6, 14, 22, 30}; odd lanes get p1, p3, p5, p7.
    const ops::MulHiLo128 h = ops::phmadh(a, b);
    CHECK128(h.rd, W(30u, 22u, 14u, 6u));
    CHECK128(h.lo, W(12u, 22u, 4u, 6u));
    CHECK128(h.hi, W(16u, 30u, 8u, 14u));
    // PHMSBH: s = p[2i+1] - p[2i] = 2 each; odd lanes get ~p[2i+1].
    const ops::MulHiLo128 d = ops::phmsbh(a, b);
    CHECK128(d.rd, W(2u, 2u, 2u, 2u));
    CHECK128(d.lo, W(~12u, 2u, ~4u, 2u));
    CHECK128(d.hi, W(~16u, 2u, ~8u, 2u));
    // PMADDH/PMSUBH accumulate lane by lane into the lane that receives the product.
    const u128 one = W(1u, 1u, 1u, 1u);
    const ops::MulHiLo128 ma = ops::pmaddh(one, one, a, b);
    CHECK128(ma.lo, W(13u, 11u, 5u, 3u));
    CHECK128(ma.hi, W(17u, 15u, 9u, 7u));
    const ops::MulHiLo128 ms = ops::pmsubh(one, one, a, b);
    CHECK128(ms.lo, W(u32(1 - 12), u32(1 - 10), u32(1 - 4), u32(1 - 2)));
    // -32768 * -32768 = 0x40000000 (no overflow in the 32-bit product).
    CHECK(ops::pmulth(W(0, 0, 0, 0x8000u), W(0, 0, 0, 0x8000u)).lo.w[0] == 0x40000000u);
}

TEST_CASE("mmi: parallel divides follow div32/divu32 (zero divisor, INT_MIN / -1)") {
    // PDIVW lane 0: 7 / 0 -> q = -1, r = 7; lane 2: INT_MIN / -1 -> q = INT_MIN, r = 0.
    const ops::HiLo128 q = ops::pdivw(W(0, 0x80000000u, 0, 7u), W(0, 0xFFFFFFFFu, 0, 0u));
    CHECK128(q.lo, D(0xFFFFFFFF80000000ull, 0xFFFFFFFFFFFFFFFFull));
    CHECK128(q.hi, D(0, 7u));
    // Negative dividend / 0 -> q = +1, r = dividend (sign-extended).
    const ops::HiLo128 n = ops::pdivw(W(0, 0, 0, 0xFFFFFFF9u), W(0, 0, 0, 0));
    CHECK(n.lo.d[0] == 1u);
    CHECK(n.hi.d[0] == 0xFFFFFFFFFFFFFFF9ull);
    // -7 / 2 = -3 r -1 (truncating).
    const ops::HiLo128 t = ops::pdivw(W(0, 0, 0, 0xFFFFFFF9u), W(0, 0, 0, 2u));
    CHECK(t.lo.d[0] == 0xFFFFFFFFFFFFFFFDull);
    CHECK(t.hi.d[0] == 0xFFFFFFFFFFFFFFFFull);
    // PDIVUW: 0xFFFFFFFF / 0 -> q = 0xFFFFFFFF (sign-extended), r = dividend.
    const ops::HiLo128 u = ops::pdivuw(W(0, 0, 0, 0xFFFFFFFFu), W(0, 0, 0, 0));
    CHECK(u.lo.d[0] == 0xFFFFFFFFFFFFFFFFull);
    CHECK(u.hi.d[0] == 0xFFFFFFFFFFFFFFFFull);
    // PDIVBW: every word / sext(rt.h[0]); rt.h[0] = 0xFFFE = -2; lanes {10, -10, INT_MIN, 3}.
    const ops::HiLo128 b = ops::pdivbw(W(3u, 0x80000000u, 0xFFFFFFF6u, 10u), W(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x0005FFFEu));
    CHECK128(b.lo, W(0xFFFFFFFFu, 0x40000000u, 5u, 0xFFFFFFFBu));
    CHECK128(b.hi, W(1u, 0u, 0u, 0u));
}

TEST_CASE("mmi: PMFHL variants and PMTHL.LW lane maps") {
    const u128 hi = W(0x0000000Au, 0x00070009u, 0x00000008u, 0x00060005u);
    const u128 lo = W(0x00000004u, 0x00030003u, 0x00000002u, 0x00010001u);
    CHECK128(ops::pmfhl_lw(hi, lo), W(0x00070009u, 0x00030003u, 0x00060005u, 0x00010001u));  // {LO0, HI0, LO2, HI2}
    CHECK128(ops::pmfhl_uw(hi, lo), W(0x0000000Au, 0x00000004u, 0x00000008u, 0x00000002u));  // {LO1, HI1, LO3, HI3}
    // .LH: halfword 0 of each word: {LO.h0, LO.h2, HI.h0, HI.h2, LO.h4, LO.h6, HI.h4, HI.h6}.
    CHECK128(ops::pmfhl_lh(hi, lo), W(0x000A0009u, 0x00040003u, 0x00080005u, 0x00020001u));
    // .SH: the same lanes, each word saturated to 16 bits: LO.w0 0x00010001 -> 0x7FFF, HI.w0 -1
    // stays 0xFFFF, HI.w2 0x00070009 -> 0x7FFF, HI.w3 0xFFFF0000 -> 0x8000, small ones stay.
    const u128 big = W(0xFFFF0000u, 0x00070009u, 0x00000001u, 0xFFFFFFFFu);
    CHECK128(ops::pmfhl_sh(big, lo), W(0x80007FFFu, 0x00047FFFu, 0x0001FFFFu, 0x00027FFFu));
    // .SLW: HI.w[k]:LO.w[k] (k = 0, 2) saturated to 32 bits, sign-extended to 64:
    // 0x00000000:0x80000000 = +2^31 -> 0x7FFFFFFF; 0xFFFFFFFF:0x80000000 = -2^31 -> fits.
    const u128 shi = W(0, 0xFFFFFFFFu, 0, 0);
    const u128 slo = W(0, 0x80000000u, 0, 0x80000000u);
    CHECK128(ops::pmfhl_slw(shi, slo), D(0xFFFFFFFF80000000ull, 0x000000007FFFFFFFull));
    // 0x00000001:0x00000000 = 2^32 -> INT_MAX; 0xFFFFFFFE:0x00000000 -> INT_MIN.
    CHECK128(ops::pmfhl_slw(W(0, 0xFFFFFFFEu, 0, 1u), W(0, 0, 0, 0)), D(0xFFFFFFFF80000000ull, 0x7FFFFFFFull));
    // PMTHL.LW: LO.w0 = rs.w0, HI.w0 = rs.w1, LO.w2 = rs.w2, HI.w2 = rs.w3; w1/w3 of HI/LO kept.
    const ops::HiLo128 t = ops::pmthl_lw(hi, lo, W(0xD3u, 0xC2u, 0xB1u, 0xA0u));
    CHECK128(t.lo, W(0x00000004u, 0xC2u, 0x00000002u, 0xA0u));
    CHECK128(t.hi, W(0x0000000Au, 0xD3u, 0x00000008u, 0xB1u));
}

TEST_CASE("mmi: PLZCW counts leading sign bits minus one per word, rd upper half kept") {
    CHECK(ops::plzcw(0x0000000000000000ull) == 0x0000001F0000001Full);
    CHECK(ops::plzcw(0xFFFFFFFF00000001ull) == 0x0000001F0000001Eull);
    CHECK(ops::plzcw(0x8000000040000000ull) == 0x0000000000000000ull);
    CHECK(ops::plzcw(0x0000FFFFFFFF8000ull) == 0x0000000F00000010ull);
    Cpu c;
    c.ctx->gpr[1].d[0] = 1u;
    c.ctx->gpr[3] = W(0xAAAAAAAAu, 0xBBBBBBBBu, 0, 0);
    c.run({MMI(mm::PLZCW, 3, 1, 0)});
    CHECK128(c.ctx->gpr[3], W(0xAAAAAAAAu, 0xBBBBBBBBu, 0x1Fu, 0x1Eu));
}

TEST_CASE("mmi: packed shift amounts are 4 bits (halfwords) / 5 bits (words)") {
    const u128 t = W(0x80000001u, 0x80000001u, 0x80018001u, 0x80018001u);
    CHECK128(ops::psllh(t, 1), W(0x00000002u, 0x00000002u, 0x00020002u, 0x00020002u));
    CHECK128(ops::psllh(t, 17), ops::psllh(t, 1));  // 17 & 15 = 1
    CHECK128(ops::psrah(t, 15), W(0xFFFF0000u, 0xFFFF0000u, 0xFFFFFFFFu, 0xFFFFFFFFu));
    CHECK128(ops::psrlh(t, 15), W(0x00010000u, 0x00010000u, 0x00010001u, 0x00010001u));
    CHECK128(ops::psraw(t, 31), W(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
    CHECK128(ops::psrlw(t, 31), W(1u, 1u, 1u, 1u));
    CHECK128(ops::psllw(t, 31), W(0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u));
    // Variable word shifts: lanes 0 and 2 only, amount = low 5 bits of rs.w[k], 32-bit result
    // sign-extended into rd.d[k]. rs.w0 = 33 -> 1.
    const u128 v = W(0xDEADu, 0x40000000u, 0xDEADu, 0x40000000u);
    const u128 s = W(0, 1u, 0, 33u);
    CHECK128(ops::psllvw(v, s), D(0xFFFFFFFF80000000ull, 0xFFFFFFFF80000000ull));
    CHECK128(ops::psrlvw(W(0, 0x80000000u, 0, 0x80000000u), W(0, 31u, 0, 0)), D(1u, 0xFFFFFFFF80000000ull));
    CHECK128(ops::psravw(W(0, 0x80000000u, 0, 0x80000000u), W(0, 31u, 0, 4u)), D(0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFF8000000ull));
}

TEST_CASE("mmi: QFSRV funnel-shifts rs:rt right by SA bytes (hardware funnel.expected rows)") {
    // funnel.cpp: rs = C_SHIFT_PATTERN1, rt = C_SHIFT_PATTERN2, SA set with MTSAB $0, i.
    const u128 p1 = W(0xDEADBEEFu, 0x11223344u, 0x9ABCDEF0u, 0x12345678u);
    const u128 p2 = W(0x1337C0DEu, 0xFFFFFFFFu, 0x12121212u, 0xAABBCCDDu);
    struct Q {
        s32 i;
        u128 want;
    };
    const Q rows[] = {
        {0, W(0x1337c0deu, 0xffffffffu, 0x12121212u, 0xaabbccddu)},
        {1, W(0x781337c0u, 0xdeffffffu, 0xff121212u, 0x12aabbccu)},
        {2, W(0x56781337u, 0xc0deffffu, 0xffff1212u, 0x1212aabbu)},
        {3, W(0x34567813u, 0x37c0deffu, 0xffffff12u, 0x121212aau)},
        {4, W(0x12345678u, 0x1337c0deu, 0xffffffffu, 0x12121212u)},
        {7, W(0xbcdef012u, 0x34567813u, 0x37c0deffu, 0xffffff12u)},
        {8, W(0x9abcdef0u, 0x12345678u, 0x1337c0deu, 0xffffffffu)},
        {9, W(0x449abcdeu, 0xf0123456u, 0x781337c0u, 0xdeffffffu)},
        {15, W(0xadbeef11u, 0x2233449au, 0xbcdef012u, 0x34567813u)},
        {16, W(0x1337c0deu, 0xffffffffu, 0x12121212u, 0xaabbccddu)},
        {17, W(0x781337c0u, 0xdeffffffu, 0xff121212u, 0x12aabbccu)},
    };
    for (const Q& r : rows) {
        INFO("mtsab $0, ", r.i);
        CHECK128(ops::qfsrv(p1, p2, ops::mtsab(0, u32(r.i))), r.want);
        Cpu c;
        c.ctx->gpr[1] = p1;
        c.ctx->gpr[2] = p2;
        c.run({RI(ri::MTSAB, 0, r.i), MMI(mm::MMI1, 3, 1, 2, mm::mmi1::QFSRV)});
        CHECK128(c.ctx->gpr[3], r.want);
    }
    // MTSA 1 then QFSRV rd, p1, p1: a one-byte rotate (funnel.expected "mtsa ... before qfsrv").
    Cpu c;
    c.ctx->gpr[1] = p1;
    c.ctx->gpr[4].d[0] = 1u;
    c.run({mk_rtype(opc::SPECIAL, 4, 0, 0, 0, sp::MTSA), MMI(mm::MMI1, 3, 1, 1, mm::mmi1::QFSRV)});
    CHECK128(c.ctx->gpr[3], W(0x78deadbeu, 0xef112233u, 0x449abcdeu, 0xf0123456u));
    // MTSAH 7 -> SA = 14 bytes (funnel.expected: MFSA reads 0xe).
    CHECK(ops::mtsah(0, 7) == 14u);
}

TEST_CASE("mmi: $zero destination drops rd but the HI/LO results still land") {
    Cpu c;
    c.ctx->gpr[1] = W(0, 0, 0, 3u);
    c.ctx->gpr[2] = W(0, 0, 0, 5u);
    c.run({MMI(mm::MMI2, 0, 1, 2, mm::mmi2::PMULTW), MMI(mm::MMI0, 0, 1, 2, mm::mmi0::PADDW)});
    CHECK128(c.ctx->gpr[0], W(0, 0, 0, 0));
    CHECK(c.ctx->lo.d[0] == 15u);
    CHECK(c.ctx->hi.d[0] == 0u);
}

TEST_CASE("mmi: every MMI result writes all 128 bits of rd") {
    // rd starts as all ones; PADDW of zeros must clear the whole quadword (not just d[0]).
    Cpu c;
    c.ctx->gpr[3] = W(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    c.run({MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), MMI(mm::MMI2, 4, 0, 0, mm::mmi2::PMFHI)});
    CHECK128(c.ctx->gpr[3], W(0, 0, 0, 0));
}
