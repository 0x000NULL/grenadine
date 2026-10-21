// COP1 (M1.5): the EE FPU, checked three ways against one set of real-hardware vectors:
//   1. the ps2::ops COP1 helpers directly (platforms/ps2/include/ps2/r5900_ops.h, which wrap
//      ps2/ps2float.h and own the FCR31 model),
//   2. the fallback interpreter executing the encoded instruction sequence the driver used,
//   3. the emitter: the generated C++ for each op calls the same helper with the same operands
//      in the same order as the interpreter (parity by construction), and a function holding
//      every COP1 op and BC1 form compiles under -Wall -Wextra -Werror.
//
// Vector provenance. Every row below is a line of the ps2autotests conformance target's
// real-hardware recordings (third_party/ps2autotests, ISC, see TARGETS.md / LICENSES.md):
// tests/cpu/ee_fpu/{arithmetic,muldiv,sqrt,compare,convert}.expected -- ALL rows those drivers
// produce (901) -- plus the fcr, transfer and branch recordings, reproduced as programs. The
// operand values are the printed hex or the CF_* constants of ee_fpu/shared.h; the expected
// values are the printed hardware results, copied verbatim (tables generated from the .expected
// text, never from a float model). `line` is the 1-based line in the .expected file.
//
// How the drivers observe results (and so how the rows are replayed):
//   - FFF/FF ops (add.s fd, fs, ft ...): fd is printed directly.
//   - ACC forms: ACC is printed through `madd.s $f4, -0, +0` (ACC + (-0 * +0)).
//   - madd/msub/madda/msuba first load ACC with `adda.s a, -0` (the "(acc)" column is `a`).
//   - c.cond.S: the C bit (FCR31 bit 23) read back with cfc1.
// Not replayed: ee_fpu/branchdelay.expected (a branch in a branch delay slot, hardware prints
// 4 / 2). That is the generic branch-in-delay-slot policy (interp.cpp: the inner branch is
// ignored; the lifter refuses the function), not COP1 semantics.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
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
#include "support/paths.h"

using namespace recomp;
using namespace recomp::rt;
using recomp::test::mk_itype;
using recomp::test::mk_rtype;
namespace ops = ps2::ops;

namespace {

namespace fs = std::filesystem;
namespace opc = ps2::ee::opc;
namespace sp = ps2::ee::opc::special;
namespace c1 = ps2::ee::opc::cop1;

constexpr u32 kBase = 0x00100000u;
constexpr u32 kBreak = mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK);
constexpr u32 kNop = 0u;
constexpr u32 kNegZero = 0x80000000u;
constexpr u32 kPosZero = 0u;

/// fmt = S: `fn fd, fs, ft` (ft = bits 20..16, fs = 15..11, fd = 10..6).
constexpr u32 S(u32 fn, u32 fd, u32 fs, u32 ft) { return mk_rtype(opc::COP1, c1::S, ft, fs, fd, fn); }
/// fmt = W: `fn fd, fs`.
constexpr u32 Wf(u32 fn, u32 fd, u32 fs) { return mk_rtype(opc::COP1, c1::W, 0, fs, fd, fn); }
/// MFC1/MTC1/CFC1/CTC1 rt, $fs.
constexpr u32 XFER(u32 sub, u32 rt, u32 fs) { return mk_rtype(opc::COP1, sub, rt, fs, 0, 0); }
constexpr u32 BC1(u32 cond, s32 off) { return mk_itype(opc::COP1, c1::BC1, cond, off); }
constexpr u32 LWC1(u32 ft, u32 base, s32 off) { return mk_itype(opc::LWC1, base, ft, off); }
constexpr u32 SWC1(u32 ft, u32 base, s32 off) { return mk_itype(opc::SWC1, base, ft, off); }
constexpr u32 LUI(u32 rt, u32 imm) { return mk_itype(opc::LUI, 0, rt, s32(imm)); }
constexpr u32 ORI(u32 rt, u32 rs, u32 imm) { return mk_itype(opc::ORI, rs, rt, s32(imm)); }
constexpr u32 BEQ(u32 rs, u32 rt, s32 off) { return mk_itype(opc::BEQ, rs, rt, off); }

// Encoding anchors, packed by hand from the field layout (op 0x11 | fmt | ft | fs | fd | funct):
// add.s $f0,$f2,$f4 = 0x11<<26 | 0x10<<21 | 4<<16 | 2<<11 | 0<<6 | 0x00.
static_assert(S(c1::s::ADD, 0, 2, 4) == 0x46041000u);
// c.lt.s $f1,$f2 = 0x11<<26 | 0x10<<21 | 2<<16 | 1<<11 | 0x34.
static_assert(S(c1::s::C_LT, 0, 1, 2) == 0x46020834u);
// bc1tl +1 = 0x11<<26 | 0x08<<21 | 3<<16 | 1.
static_assert(BC1(c1::BC1TL, 1) == 0x45030001u);

struct Row {
    const char* op;
    int line;
    u32 acc;
    u32 fs;
    u32 ft;
    u32 want;
    u32 want_acc;
};

// 273 rows of ee_fpu/arithmetic.expected: {op, line, acc, fs, ft, want, want_acc}.
const Row kArithmetic[] = {
    {"abs", 3, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"abs", 4, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"abs", 5, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"abs", 6, 0x00000000u, 0x40000000u, 0x00000000u, 0x40000000u, 0x00000000u},
    {"abs", 7, 0x00000000u, 0x40400000u, 0x00000000u, 0x40400000u, 0x00000000u},
    {"abs", 8, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"abs", 9, 0x00000000u, 0xffffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"abs", 10, 0x00000000u, 0x7f800000u, 0x00000000u, 0x7f800000u, 0x00000000u},
    {"abs", 11, 0x00000000u, 0xff800000u, 0x00000000u, 0x7f800000u, 0x00000000u},
    {"abs", 12, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"abs", 13, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"abs", 14, 0x00000000u, 0xbf800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"abs", 15, 0x00000000u, 0x3fffffffu, 0x00000000u, 0x3fffffffu, 0x00000000u},
    {"abs", 16, 0x00000000u, 0x7f800001u, 0x00000000u, 0x7f800001u, 0x00000000u},
    {"abs", 17, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"abs", 18, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"abs", 19, 0x00000000u, 0xffffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"abs", 20, 0x00000000u, 0x00001337u, 0x00000000u, 0x00001337u, 0x00000000u},
    {"abs", 21, 0x00000000u, 0xdeadbeefu, 0x00000000u, 0x5eadbeefu, 0x00000000u},
    {"add", 24, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"add", 25, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"add", 26, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"add", 27, 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"add", 28, 0x00000000u, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"add", 29, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"add", 30, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"add", 31, 0x00000000u, 0x40000000u, 0x40000000u, 0x40800000u, 0x00000000u},
    {"add", 32, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40800000u, 0x00000000u},
    {"add", 33, 0x00000000u, 0x40400000u, 0x40400000u, 0x40c00000u, 0x00000000u},
    {"add", 34, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"add", 35, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"add", 36, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"add", 37, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"add", 38, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"add", 39, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"add", 40, 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u},
    {"add", 41, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"add", 42, 0x00000000u, 0xff800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"add", 43, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"add", 44, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"add", 45, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"add", 46, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u, 0x00000000u},
    {"add", 47, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x403fffffu, 0x00000000u},
    {"add", 48, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"add", 49, 0x00000000u, 0x00000001u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"add", 50, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x403fffffu, 0x00000000u},
    {"add", 51, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"add", 52, 0x00000000u, 0x3f800000u, 0x00000001u, 0x3f800000u, 0x00000000u},
    {"add", 53, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"add", 54, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"add", 55, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"add", 56, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"add", 57, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"add", 58, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"add", 59, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0xdeadbeefu, 0x00000000u},
    {"adda", 62, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"adda", 63, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"adda", 64, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"adda", 65, 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"adda", 66, 0x00000000u, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"adda", 67, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"adda", 68, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"adda", 69, 0x00000000u, 0x40000000u, 0x40000000u, 0x40800000u, 0x00000000u},
    {"adda", 70, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40800000u, 0x00000000u},
    {"adda", 71, 0x00000000u, 0x40400000u, 0x40400000u, 0x40c00000u, 0x00000000u},
    {"adda", 72, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"adda", 73, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"adda", 74, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"adda", 75, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"adda", 76, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"adda", 77, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"adda", 78, 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u},
    {"adda", 79, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"adda", 80, 0x00000000u, 0xff800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"adda", 81, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"adda", 82, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"adda", 83, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"adda", 84, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u, 0x00000000u},
    {"adda", 85, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x403fffffu, 0x00000000u},
    {"adda", 86, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"adda", 87, 0x00000000u, 0x00000001u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"adda", 88, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x403fffffu, 0x00000000u},
    {"adda", 89, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"adda", 90, 0x00000000u, 0x3f800000u, 0x00000001u, 0x3f800000u, 0x00000000u},
    {"adda", 91, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"adda", 92, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"adda", 93, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"adda", 94, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"adda", 95, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"adda", 96, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"adda", 97, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0xdeadbeefu, 0x00000000u},
    {"max", 100, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"max", 101, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"max", 102, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"max", 103, 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"max", 104, 0x00000000u, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"max", 105, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"max", 106, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"max", 107, 0x00000000u, 0x40000000u, 0x40000000u, 0x40000000u, 0x00000000u},
    {"max", 108, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40400000u, 0x00000000u},
    {"max", 109, 0x00000000u, 0x40400000u, 0x40400000u, 0x40400000u, 0x00000000u},
    {"max", 110, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"max", 111, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"max", 112, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"max", 113, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"max", 114, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"max", 115, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"max", 116, 0x00000000u, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u},
    {"max", 117, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x00000000u},
    {"max", 118, 0x00000000u, 0xff800000u, 0x7f800000u, 0x7f800000u, 0x00000000u},
    {"max", 119, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"max", 120, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"max", 121, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"max", 122, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x3f800000u, 0x00000000u},
    {"max", 123, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"max", 124, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"max", 125, 0x00000000u, 0x00000001u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"max", 126, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3fffffffu, 0x00000000u},
    {"max", 127, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"max", 128, 0x00000000u, 0x3f800000u, 0x00000001u, 0x3f800000u, 0x00000000u},
    {"max", 129, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"max", 130, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"max", 131, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"max", 132, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x3f800000u, 0x00000000u},
    {"max", 133, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"max", 134, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"max", 135, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00001337u, 0x00000000u},
    {"min", 138, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"min", 139, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"min", 140, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"min", 141, 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"min", 142, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"min", 143, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"min", 144, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"min", 145, 0x00000000u, 0x40000000u, 0x40000000u, 0x40000000u, 0x00000000u},
    {"min", 146, 0x00000000u, 0x40400000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"min", 147, 0x00000000u, 0x40400000u, 0x40400000u, 0x40400000u, 0x00000000u},
    {"min", 148, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"min", 149, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"min", 150, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"min", 151, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"min", 152, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"min", 153, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"min", 154, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"min", 155, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x00000000u},
    {"min", 156, 0x00000000u, 0xff800000u, 0x7f800000u, 0xff800000u, 0x00000000u},
    {"min", 157, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"min", 158, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"min", 159, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"min", 160, 0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u, 0x00000000u},
    {"min", 161, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"min", 162, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"min", 163, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"min", 164, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3f800000u, 0x00000000u},
    {"min", 165, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x3f800000u, 0x00000000u},
    {"min", 166, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000001u, 0x00000000u},
    {"min", 167, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"min", 168, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"min", 169, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x3f800000u, 0x00000000u},
    {"min", 170, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"min", 171, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"min", 172, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"min", 173, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0xdeadbeefu, 0x00000000u},
    {"mov", 176, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mov", 177, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"mov", 178, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"mov", 179, 0x00000000u, 0x40000000u, 0x00000000u, 0x40000000u, 0x00000000u},
    {"mov", 180, 0x00000000u, 0x40400000u, 0x00000000u, 0x40400000u, 0x00000000u},
    {"mov", 181, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"mov", 182, 0x00000000u, 0xffffffffu, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"mov", 183, 0x00000000u, 0x7f800000u, 0x00000000u, 0x7f800000u, 0x00000000u},
    {"mov", 184, 0x00000000u, 0xff800000u, 0x00000000u, 0xff800000u, 0x00000000u},
    {"mov", 185, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mov", 186, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"mov", 187, 0x00000000u, 0xbf800000u, 0x00000000u, 0xbf800000u, 0x00000000u},
    {"mov", 188, 0x00000000u, 0x3fffffffu, 0x00000000u, 0x3fffffffu, 0x00000000u},
    {"mov", 189, 0x00000000u, 0x7f800001u, 0x00000000u, 0x7f800001u, 0x00000000u},
    {"mov", 190, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"mov", 191, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"mov", 192, 0x00000000u, 0xffffffffu, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"mov", 193, 0x00000000u, 0x00001337u, 0x00000000u, 0x00001337u, 0x00000000u},
    {"mov", 194, 0x00000000u, 0xdeadbeefu, 0x00000000u, 0xdeadbeefu, 0x00000000u},
    {"neg", 197, 0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"neg", 198, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"neg", 199, 0x00000000u, 0x3f800000u, 0x00000000u, 0xbf800000u, 0x00000000u},
    {"neg", 200, 0x00000000u, 0x40000000u, 0x00000000u, 0xc0000000u, 0x00000000u},
    {"neg", 201, 0x00000000u, 0x40400000u, 0x00000000u, 0xc0400000u, 0x00000000u},
    {"neg", 202, 0x00000000u, 0x7fffffffu, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"neg", 203, 0x00000000u, 0xffffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"neg", 204, 0x00000000u, 0x7f800000u, 0x00000000u, 0xff800000u, 0x00000000u},
    {"neg", 205, 0x00000000u, 0xff800000u, 0x00000000u, 0x7f800000u, 0x00000000u},
    {"neg", 206, 0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"neg", 207, 0x00000000u, 0x3f800000u, 0x00000000u, 0xbf800000u, 0x00000000u},
    {"neg", 208, 0x00000000u, 0xbf800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"neg", 209, 0x00000000u, 0x3fffffffu, 0x00000000u, 0xbfffffffu, 0x00000000u},
    {"neg", 210, 0x00000000u, 0x7f800001u, 0x00000000u, 0xff800001u, 0x00000000u},
    {"neg", 211, 0x00000000u, 0x00000001u, 0x00000000u, 0x80000001u, 0x00000000u},
    {"neg", 212, 0x00000000u, 0x7fffffffu, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"neg", 213, 0x00000000u, 0xffffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"neg", 214, 0x00000000u, 0x00001337u, 0x00000000u, 0x80001337u, 0x00000000u},
    {"neg", 215, 0x00000000u, 0xdeadbeefu, 0x00000000u, 0x5eadbeefu, 0x00000000u},
    {"sub", 218, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sub", 219, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"sub", 220, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"sub", 221, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"sub", 222, 0x00000000u, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"sub", 223, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"sub", 224, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"sub", 225, 0x00000000u, 0x40000000u, 0x40000000u, 0x00000000u, 0x00000000u},
    {"sub", 226, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"sub", 227, 0x00000000u, 0x40400000u, 0x40400000u, 0x00000000u, 0x00000000u},
    {"sub", 228, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"sub", 229, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"sub", 230, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"sub", 231, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"sub", 232, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"sub", 233, 0x00000000u, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"sub", 234, 0x00000000u, 0x00000000u, 0x7f800000u, 0xff800000u, 0x00000000u},
    {"sub", 235, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"sub", 236, 0x00000000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"sub", 237, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sub", 238, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"sub", 239, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"sub", 240, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x40000000u, 0x00000000u},
    {"sub", 241, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3f7ffffeu, 0x00000000u},
    {"sub", 242, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"sub", 243, 0x00000000u, 0x00000001u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"sub", 244, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0xbf7ffffeu, 0x00000000u},
    {"sub", 245, 0x00000000u, 0x3f800000u, 0x7f800001u, 0xff800001u, 0x00000000u},
    {"sub", 246, 0x00000000u, 0x3f800000u, 0x00000001u, 0x3f800000u, 0x00000000u},
    {"sub", 247, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"sub", 248, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"sub", 249, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"sub", 250, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"sub", 251, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"sub", 252, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"sub", 253, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x5eadbeefu, 0x00000000u},
    {"suba", 256, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"suba", 257, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"suba", 258, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"suba", 259, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"suba", 260, 0x00000000u, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"suba", 261, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"suba", 262, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"suba", 263, 0x00000000u, 0x40000000u, 0x40000000u, 0x00000000u, 0x00000000u},
    {"suba", 264, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"suba", 265, 0x00000000u, 0x40400000u, 0x40400000u, 0x00000000u, 0x00000000u},
    {"suba", 266, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"suba", 267, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"suba", 268, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"suba", 269, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"suba", 270, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"suba", 271, 0x00000000u, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"suba", 272, 0x00000000u, 0x00000000u, 0x7f800000u, 0xff800000u, 0x00000000u},
    {"suba", 273, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"suba", 274, 0x00000000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"suba", 275, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"suba", 276, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"suba", 277, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"suba", 278, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x40000000u, 0x00000000u},
    {"suba", 279, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3f7ffffeu, 0x00000000u},
    {"suba", 280, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"suba", 281, 0x00000000u, 0x00000001u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"suba", 282, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0xbf7ffffeu, 0x00000000u},
    {"suba", 283, 0x00000000u, 0x3f800000u, 0x7f800001u, 0xff800001u, 0x00000000u},
    {"suba", 284, 0x00000000u, 0x3f800000u, 0x00000001u, 0x3f800000u, 0x00000000u},
    {"suba", 285, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"suba", 286, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"suba", 287, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"suba", 288, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"suba", 289, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"suba", 290, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"suba", 291, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x5eadbeefu, 0x00000000u},
};

// 344 rows of ee_fpu/muldiv.expected: {op, line, acc, fs, ft, want, want_acc}.
const Row kMuldiv[] = {
    {"div", 3, 0x00000000u, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"div", 4, 0x00000000u, 0x00000000u, 0x80000000u, 0xffffffffu, 0x00000000u},
    {"div", 5, 0x00000000u, 0x80000000u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"div", 6, 0x00000000u, 0x80000000u, 0x80000000u, 0x7fffffffu, 0x00000000u},
    {"div", 7, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"div", 8, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"div", 9, 0x00000000u, 0x3f800000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"div", 10, 0x00000000u, 0x40000000u, 0x40000000u, 0x3f800000u, 0x00000000u},
    {"div", 11, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40400000u, 0x00000000u},
    {"div", 12, 0x00000000u, 0x40400000u, 0x40400000u, 0x3f800000u, 0x00000000u},
    {"div", 13, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x3f800000u, 0x00000000u},
    {"div", 14, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0xbf800000u, 0x00000000u},
    {"div", 15, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xbf800000u, 0x00000000u},
    {"div", 16, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x3f800000u, 0x00000000u},
    {"div", 17, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"div", 18, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"div", 19, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"div", 20, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x3f800000u, 0x00000000u},
    {"div", 21, 0x00000000u, 0xff800000u, 0x7f800000u, 0xbf800000u, 0x00000000u},
    {"div", 22, 0x00000000u, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"div", 23, 0x00000000u, 0x00000000u, 0x80000000u, 0xffffffffu, 0x00000000u},
    {"div", 24, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"div", 25, 0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u, 0x00000000u},
    {"div", 26, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"div", 27, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"div", 28, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"div", 29, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3f000001u, 0x00000000u},
    {"div", 30, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x00000000u, 0x00000000u},
    {"div", 31, 0x00000000u, 0x3f800000u, 0x00000001u, 0x7fffffffu, 0x00000000u},
    {"div", 32, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"div", 33, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"div", 34, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"div", 35, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x80000000u, 0x00000000u},
    {"div", 36, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x3f800000u, 0x00000000u},
    {"div", 37, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x3f800000u, 0x00000000u},
    {"div", 38, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x80000000u, 0x00000000u},
    {"madd", 41, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madd", 42, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madd", 43, 0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u},
    {"madd", 44, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madd", 45, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madd", 46, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x80000000u},
    {"madd", 47, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"madd", 48, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"madd", 49, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x3f800000u},
    {"madd", 50, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x3f800000u},
    {"madd", 51, 0x40000000u, 0x40000000u, 0x40000000u, 0x40c00000u, 0x40000000u},
    {"madd", 52, 0x40400000u, 0x40400000u, 0x3f800000u, 0x40c00000u, 0x40400000u},
    {"madd", 53, 0x00000000u, 0x40400000u, 0x40400000u, 0x41100000u, 0x00000000u},
    {"madd", 54, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"madd", 55, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x7fffffffu},
    {"madd", 56, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu},
    {"madd", 57, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0xffffffffu},
    {"madd", 58, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"madd", 59, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x7fffffffu},
    {"madd", 60, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu},
    {"madd", 61, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"madd", 62, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"madd", 63, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0xffffffffu},
    {"madd", 64, 0xffffffffu, 0x00000000u, 0x00000000u, 0xffffffffu, 0xffffffffu},
    {"madd", 65, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madd", 66, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"madd", 67, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"madd", 68, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"madd", 69, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x7f800000u},
    {"madd", 70, 0x00000000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"madd", 71, 0xff800000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0xff800000u},
    {"madd", 72, 0xff800000u, 0x00000000u, 0x00000000u, 0xff800000u, 0xff800000u},
    {"madd", 73, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madd", 74, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madd", 75, 0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x80000000u},
    {"madd", 76, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u},
    {"madd", 77, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"madd", 78, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x3f800000u},
    {"madd", 79, 0x00000001u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"madd", 80, 0x00000001u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"madd", 81, 0x7f800001u, 0x3f800000u, 0x3f800000u, 0x7f800001u, 0x7f800001u},
    {"madd", 82, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7fffffffu, 0x7f800001u},
    {"madd", 83, 0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u, 0x00000000u},
    {"madd", 84, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"madd", 85, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"madd", 86, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"madd", 87, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3ffffffeu, 0x00000000u},
    {"madd", 88, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"madd", 89, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"madd", 90, 0x00000000u, 0x3fffffffu, 0x3fffffffu, 0x407ffffeu, 0x00000000u},
    {"madd", 91, 0x00000000u, 0x7f800001u, 0x7f800001u, 0x7fffffffu, 0x00000000u},
    {"madd", 92, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"madd", 93, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"madd", 94, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"madd", 95, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7ffffffeu, 0x00000000u},
    {"madd", 96, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xfffffffeu, 0x00000000u},
    {"madd", 97, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"madd", 98, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"madd", 99, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"madda", 102, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madda", 103, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madda", 104, 0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"madda", 105, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madda", 106, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madda", 107, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madda", 108, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"madda", 109, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"madda", 110, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"madda", 111, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"madda", 112, 0x40000000u, 0x40000000u, 0x40000000u, 0x40c00000u, 0x00000000u},
    {"madda", 113, 0x40400000u, 0x40400000u, 0x3f800000u, 0x40c00000u, 0x00000000u},
    {"madda", 114, 0x00000000u, 0x40400000u, 0x40400000u, 0x41100000u, 0x00000000u},
    {"madda", 115, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 116, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"madda", 117, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 118, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 119, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"madda", 120, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"madda", 121, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"madda", 122, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"madda", 123, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 124, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 125, 0xffffffffu, 0x00000000u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"madda", 126, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madda", 127, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"madda", 128, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"madda", 129, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"madda", 130, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"madda", 131, 0x00000000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"madda", 132, 0xff800000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"madda", 133, 0xff800000u, 0x00000000u, 0x00000000u, 0xff800000u, 0x00000000u},
    {"madda", 134, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madda", 135, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"madda", 136, 0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"madda", 137, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"madda", 138, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"madda", 139, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x40000000u, 0x00000000u},
    {"madda", 140, 0x00000001u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"madda", 141, 0x00000001u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"madda", 142, 0x7f800001u, 0x3f800000u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"madda", 143, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0x7fffffffu, 0x00000000u},
    {"madda", 144, 0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u, 0x00000000u},
    {"madda", 145, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"madda", 146, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"madda", 147, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"madda", 148, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3ffffffeu, 0x00000000u},
    {"madda", 149, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"madda", 150, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"madda", 151, 0x00000000u, 0x3fffffffu, 0x3fffffffu, 0x407ffffeu, 0x00000000u},
    {"madda", 152, 0x00000000u, 0x7f800001u, 0x7f800001u, 0x7fffffffu, 0x00000000u},
    {"madda", 153, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"madda", 154, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"madda", 155, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"madda", 156, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7ffffffeu, 0x00000000u},
    {"madda", 157, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xfffffffeu, 0x00000000u},
    {"madda", 158, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 159, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"madda", 160, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"msub", 163, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msub", 164, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msub", 165, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u},
    {"msub", 166, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msub", 167, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msub", 168, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u},
    {"msub", 169, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msub", 170, 0x00000000u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"msub", 171, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u},
    {"msub", 172, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x3f800000u},
    {"msub", 173, 0x40000000u, 0x40000000u, 0x40000000u, 0xc0000000u, 0x40000000u},
    {"msub", 174, 0x40400000u, 0x40400000u, 0x3f800000u, 0x00000000u, 0x40400000u},
    {"msub", 175, 0x00000000u, 0x40400000u, 0x40400000u, 0xc1100000u, 0x00000000u},
    {"msub", 176, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"msub", 177, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x7fffffffu},
    {"msub", 178, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x7fffffffu},
    {"msub", 179, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0xffffffffu},
    {"msub", 180, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"msub", 181, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x7fffffffu},
    {"msub", 182, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0xffffffffu},
    {"msub", 183, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"msub", 184, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"msub", 185, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu},
    {"msub", 186, 0xffffffffu, 0x00000000u, 0x00000000u, 0xffffffffu, 0xffffffffu},
    {"msub", 187, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msub", 188, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"msub", 189, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"msub", 190, 0x00000000u, 0x7f800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"msub", 191, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0xffffffffu, 0x7f800000u},
    {"msub", 192, 0x00000000u, 0xff800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"msub", 193, 0xff800000u, 0xff800000u, 0x7f800000u, 0x7fffffffu, 0xff800000u},
    {"msub", 194, 0xff800000u, 0x00000000u, 0x00000000u, 0xff800000u, 0xff800000u},
    {"msub", 195, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msub", 196, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msub", 197, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u},
    {"msub", 198, 0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u},
    {"msub", 199, 0x00000000u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"msub", 200, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u},
    {"msub", 201, 0x00000001u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"msub", 202, 0x00000001u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"msub", 203, 0x7f800001u, 0x3f800000u, 0x3f800000u, 0x7f800001u, 0x7f800001u},
    {"msub", 204, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0xffffffffu, 0x7f800001u},
    {"msub", 205, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x3f800000u, 0x00000000u},
    {"msub", 206, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0xbfffffffu, 0x00000000u},
    {"msub", 207, 0x00000000u, 0x7f800001u, 0x3f800000u, 0xff800001u, 0x00000000u},
    {"msub", 208, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msub", 209, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0xbffffffeu, 0x00000000u},
    {"msub", 210, 0x00000000u, 0x3f800000u, 0x7f800001u, 0xff800001u, 0x00000000u},
    {"msub", 211, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"msub", 212, 0x00000000u, 0x3fffffffu, 0x3fffffffu, 0xc07ffffeu, 0x00000000u},
    {"msub", 213, 0x00000000u, 0x7f800001u, 0x7f800001u, 0xffffffffu, 0x00000000u},
    {"msub", 214, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"msub", 215, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"msub", 216, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"msub", 217, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0xfffffffeu, 0x00000000u},
    {"msub", 218, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x7ffffffeu, 0x00000000u},
    {"msub", 219, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"msub", 220, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"msub", 221, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"msuba", 224, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msuba", 225, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msuba", 226, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msuba", 227, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msuba", 228, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msuba", 229, 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"msuba", 230, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msuba", 231, 0x00000000u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"msuba", 232, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msuba", 233, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"msuba", 234, 0x40000000u, 0x40000000u, 0x40000000u, 0xc0000000u, 0x00000000u},
    {"msuba", 235, 0x40400000u, 0x40400000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msuba", 236, 0x00000000u, 0x40400000u, 0x40400000u, 0xc1100000u, 0x00000000u},
    {"msuba", 237, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 238, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"msuba", 239, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 240, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 241, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"msuba", 242, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"msuba", 243, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"msuba", 244, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"msuba", 245, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 246, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 247, 0xffffffffu, 0x00000000u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"msuba", 248, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msuba", 249, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"msuba", 250, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"msuba", 251, 0x00000000u, 0x7f800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"msuba", 252, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"msuba", 253, 0x00000000u, 0xff800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"msuba", 254, 0xff800000u, 0xff800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"msuba", 255, 0xff800000u, 0x00000000u, 0x00000000u, 0xff800000u, 0x00000000u},
    {"msuba", 256, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"msuba", 257, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msuba", 258, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"msuba", 259, 0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"msuba", 260, 0x00000000u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"msuba", 261, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msuba", 262, 0x00000001u, 0x3f800000u, 0x3f800000u, 0xbf800000u, 0x00000000u},
    {"msuba", 263, 0x00000001u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"msuba", 264, 0x7f800001u, 0x3f800000u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"msuba", 265, 0x7f800001u, 0x7f800001u, 0x7f800001u, 0xffffffffu, 0x00000000u},
    {"msuba", 266, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x3f800000u, 0x00000000u},
    {"msuba", 267, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0xbfffffffu, 0x00000000u},
    {"msuba", 268, 0x00000000u, 0x7f800001u, 0x3f800000u, 0xff800001u, 0x00000000u},
    {"msuba", 269, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"msuba", 270, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0xbffffffeu, 0x00000000u},
    {"msuba", 271, 0x00000000u, 0x3f800000u, 0x7f800001u, 0xff800001u, 0x00000000u},
    {"msuba", 272, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"msuba", 273, 0x00000000u, 0x3fffffffu, 0x3fffffffu, 0xc07ffffeu, 0x00000000u},
    {"msuba", 274, 0x00000000u, 0x7f800001u, 0x7f800001u, 0xffffffffu, 0x00000000u},
    {"msuba", 275, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"msuba", 276, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"msuba", 277, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"msuba", 278, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0xfffffffeu, 0x00000000u},
    {"msuba", 279, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x7ffffffeu, 0x00000000u},
    {"msuba", 280, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 281, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"msuba", 282, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"mul", 285, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mul", 286, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"mul", 287, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"mul", 288, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"mul", 289, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"mul", 290, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"mul", 291, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mul", 292, 0x00000000u, 0x40000000u, 0x40000000u, 0x40800000u, 0x00000000u},
    {"mul", 293, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40400000u, 0x00000000u},
    {"mul", 294, 0x00000000u, 0x40400000u, 0x40400000u, 0x41100000u, 0x00000000u},
    {"mul", 295, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"mul", 296, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"mul", 297, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"mul", 298, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"mul", 299, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mul", 300, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"mul", 301, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"mul", 302, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"mul", 303, 0x00000000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"mul", 304, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mul", 305, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"mul", 306, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"mul", 307, 0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u, 0x00000000u},
    {"mul", 308, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"mul", 309, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"mul", 310, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"mul", 311, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3ffffffeu, 0x00000000u},
    {"mul", 312, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"mul", 313, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"mul", 314, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"mul", 315, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"mul", 316, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7ffffffeu, 0x00000000u},
    {"mul", 317, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xfffffffeu, 0x00000000u},
    {"mul", 318, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"mul", 319, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"mul", 320, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x80000000u, 0x00000000u},
    {"mula", 323, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mula", 324, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"mula", 325, 0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"mula", 326, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"mula", 327, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"mula", 328, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"mula", 329, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mula", 330, 0x00000000u, 0x40000000u, 0x40000000u, 0x40800000u, 0x00000000u},
    {"mula", 331, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40400000u, 0x00000000u},
    {"mula", 332, 0x00000000u, 0x40400000u, 0x40400000u, 0x41100000u, 0x00000000u},
    {"mula", 333, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"mula", 334, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u},
    {"mula", 335, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xffffffffu, 0x00000000u},
    {"mula", 336, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"mula", 337, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mula", 338, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"mula", 339, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"mula", 340, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x7fffffffu, 0x00000000u},
    {"mula", 341, 0x00000000u, 0xff800000u, 0x7f800000u, 0xffffffffu, 0x00000000u},
    {"mula", 342, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"mula", 343, 0x00000000u, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u},
    {"mula", 344, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"mula", 345, 0x00000000u, 0x3f800000u, 0xbf800000u, 0xbf800000u, 0x00000000u},
    {"mula", 346, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"mula", 347, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"mula", 348, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"mula", 349, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3ffffffeu, 0x00000000u},
    {"mula", 350, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x7f800001u, 0x00000000u},
    {"mula", 351, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"mula", 352, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"mula", 353, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"mula", 354, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x7ffffffeu, 0x00000000u},
    {"mula", 355, 0x00000000u, 0x3f800000u, 0xffffffffu, 0xfffffffeu, 0x00000000u},
    {"mula", 356, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x7fffffffu, 0x00000000u},
    {"mula", 357, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x7fffffffu, 0x00000000u},
    {"mula", 358, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x80000000u, 0x00000000u},
};

// 60 rows of ee_fpu/sqrt.expected: {op, line, acc, fs, ft, want, want_acc}.
const Row kSqrt[] = {
    {"rsqrt", 3, 0x00000000u, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 4, 0x00000000u, 0x00000000u, 0x80000000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 5, 0x00000000u, 0x80000000u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"rsqrt", 6, 0x00000000u, 0x80000000u, 0x80000000u, 0xffffffffu, 0x00000000u},
    {"rsqrt", 7, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"rsqrt", 8, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"rsqrt", 9, 0x00000000u, 0x3f800000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 10, 0x00000000u, 0x40000000u, 0x40000000u, 0x3fb504f3u, 0x00000000u},
    {"rsqrt", 11, 0x00000000u, 0x40400000u, 0x3f800000u, 0x40400000u, 0x00000000u},
    {"rsqrt", 12, 0x00000000u, 0x40400000u, 0x40400000u, 0x3fddb3d7u, 0x00000000u},
    {"rsqrt", 13, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x5fb504f2u, 0x00000000u},
    {"rsqrt", 14, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x5fb504f2u, 0x00000000u},
    {"rsqrt", 15, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0xdfb504f2u, 0x00000000u},
    {"rsqrt", 16, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xdfb504f2u, 0x00000000u},
    {"rsqrt", 17, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 18, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"rsqrt", 19, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"rsqrt", 20, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x5f800000u, 0x00000000u},
    {"rsqrt", 21, 0x00000000u, 0xff800000u, 0x7f800000u, 0xdf800000u, 0x00000000u},
    {"rsqrt", 22, 0x00000000u, 0x3f800000u, 0x41c80000u, 0x3e4ccccdu, 0x00000000u},
    {"rsqrt", 23, 0x00000000u, 0x40a00000u, 0x41c80000u, 0x3f800000u, 0x00000000u},
    {"rsqrt", 24, 0x00000000u, 0x41c80000u, 0x41c80000u, 0x40a00000u, 0x00000000u},
    {"rsqrt", 25, 0x00000000u, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 26, 0x00000000u, 0x00000000u, 0x80000000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 27, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x3f800000u, 0x00000000u},
    {"rsqrt", 28, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x3f800000u, 0x00000000u},
    {"rsqrt", 29, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x3fffffffu, 0x00000000u},
    {"rsqrt", 30, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x7f800001u, 0x00000000u},
    {"rsqrt", 31, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"rsqrt", 32, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x3f3504f3u, 0x00000000u},
    {"rsqrt", 33, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x1f800000u, 0x00000000u},
    {"rsqrt", 34, 0x00000000u, 0x3f800000u, 0x00000001u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 35, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x7fffffffu, 0x00000000u},
    {"rsqrt", 36, 0x00000000u, 0xffffffffu, 0x3f800000u, 0xffffffffu, 0x00000000u},
    {"rsqrt", 37, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x1f3504f3u, 0x00000000u},
    {"rsqrt", 38, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x1f3504f3u, 0x00000000u},
    {"rsqrt", 39, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x5fb504f2u, 0x00000000u},
    {"rsqrt", 40, 0x00000000u, 0xffffffffu, 0xffffffffu, 0xdfb504f2u, 0x00000000u},
    {"rsqrt", 41, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"sqrt", 44, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sqrt", 45, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sqrt", 46, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"sqrt", 47, 0x00000000u, 0x40000000u, 0x00000000u, 0x3fb504f3u, 0x00000000u},
    {"sqrt", 48, 0x00000000u, 0x40400000u, 0x00000000u, 0x3fddb3d7u, 0x00000000u},
    {"sqrt", 49, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x5fb504f3u, 0x00000000u},
    {"sqrt", 50, 0x00000000u, 0xffffffffu, 0x00000000u, 0x5fb504f3u, 0x00000000u},
    {"sqrt", 51, 0x00000000u, 0x7f800000u, 0x00000000u, 0x5f800000u, 0x00000000u},
    {"sqrt", 52, 0x00000000u, 0xff800000u, 0x00000000u, 0x5f800000u, 0x00000000u},
    {"sqrt", 53, 0x00000000u, 0x41c80000u, 0x00000000u, 0x40a00000u, 0x00000000u},
    {"sqrt", 54, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sqrt", 55, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sqrt", 56, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"sqrt", 57, 0x00000000u, 0xbf800000u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"sqrt", 58, 0x00000000u, 0x3fffffffu, 0x00000000u, 0x3fb504f3u, 0x00000000u},
    {"sqrt", 59, 0x00000000u, 0x7f800001u, 0x00000000u, 0x5f800000u, 0x00000000u},
    {"sqrt", 60, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sqrt", 61, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x5fb504f3u, 0x00000000u},
    {"sqrt", 62, 0x00000000u, 0xffffffffu, 0x00000000u, 0x5fb504f3u, 0x00000000u},
    {"sqrt", 63, 0x00000000u, 0x00001337u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"sqrt", 64, 0x00000000u, 0xdeadbeefu, 0x00000000u, 0x4f152108u, 0x00000000u},
};

// 160 rows of ee_fpu/compare.expected: {op, line, acc, fs, ft, want, want_acc}.
const Row kCompare[] = {
    {"eq", 3, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"eq", 4, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000001u, 0x00000000u},
    {"eq", 5, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"eq", 6, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000001u, 0x00000000u},
    {"eq", 7, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 8, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"eq", 9, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"eq", 10, 0x00000000u, 0x40000000u, 0x40000000u, 0x00000001u, 0x00000000u},
    {"eq", 11, 0x00000000u, 0x40400000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 12, 0x00000000u, 0x40400000u, 0x40400000u, 0x00000001u, 0x00000000u},
    {"eq", 13, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"eq", 14, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"eq", 15, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"eq", 16, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000001u, 0x00000000u},
    {"eq", 17, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"eq", 18, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u},
    {"eq", 19, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"eq", 20, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"eq", 21, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"eq", 22, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000001u, 0x00000000u},
    {"eq", 23, 0x00000000u, 0x7f800000u, 0x7f800001u, 0x00000000u, 0x00000000u},
    {"eq", 24, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"eq", 25, 0x00000000u, 0xff800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"eq", 26, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"eq", 27, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000001u, 0x00000000u},
    {"eq", 28, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"eq", 29, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u, 0x00000000u},
    {"eq", 30, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 31, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 32, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 33, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x00000000u, 0x00000000u},
    {"eq", 34, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x00000000u, 0x00000000u},
    {"eq", 35, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"eq", 36, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 37, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"eq", 38, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"eq", 39, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"eq", 40, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"eq", 41, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000001u, 0x00000000u},
    {"eq", 42, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"f", 45, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"f", 46, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"f", 47, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"f", 48, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"f", 49, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 50, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 51, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"f", 52, 0x00000000u, 0x40000000u, 0x40000000u, 0x00000000u, 0x00000000u},
    {"f", 53, 0x00000000u, 0x40400000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 54, 0x00000000u, 0x40400000u, 0x40400000u, 0x00000000u, 0x00000000u},
    {"f", 55, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"f", 56, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"f", 57, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"f", 58, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"f", 59, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"f", 60, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"f", 61, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"f", 62, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"f", 63, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"f", 64, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"f", 65, 0x00000000u, 0x7f800000u, 0x7f800001u, 0x00000000u, 0x00000000u},
    {"f", 66, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"f", 67, 0x00000000u, 0xff800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"f", 68, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"f", 69, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"f", 70, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 71, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u, 0x00000000u},
    {"f", 72, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 73, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 74, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 75, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x00000000u, 0x00000000u},
    {"f", 76, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x00000000u, 0x00000000u},
    {"f", 77, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"f", 78, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 79, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"f", 80, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"f", 81, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"f", 82, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"f", 83, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"f", 84, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"le", 87, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"le", 88, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000001u, 0x00000000u},
    {"le", 89, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"le", 90, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000001u, 0x00000000u},
    {"le", 91, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"le", 92, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"le", 93, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"le", 94, 0x00000000u, 0x40000000u, 0x40000000u, 0x00000001u, 0x00000000u},
    {"le", 95, 0x00000000u, 0x40400000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"le", 96, 0x00000000u, 0x40400000u, 0x40400000u, 0x00000001u, 0x00000000u},
    {"le", 97, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"le", 98, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"le", 99, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"le", 100, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000001u, 0x00000000u},
    {"le", 101, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"le", 102, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000001u, 0x00000000u},
    {"le", 103, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"le", 104, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"le", 105, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000001u, 0x00000000u},
    {"le", 106, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000001u, 0x00000000u},
    {"le", 107, 0x00000000u, 0x7f800000u, 0x7f800001u, 0x00000001u, 0x00000000u},
    {"le", 108, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"le", 109, 0x00000000u, 0xff800000u, 0x7f800000u, 0x00000001u, 0x00000000u},
    {"le", 110, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"le", 111, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000001u, 0x00000000u},
    {"le", 112, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"le", 113, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u, 0x00000000u},
    {"le", 114, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"le", 115, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"le", 116, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"le", 117, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x00000001u, 0x00000000u},
    {"le", 118, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x00000001u, 0x00000000u},
    {"le", 119, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"le", 120, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"le", 121, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"le", 122, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"le", 123, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"le", 124, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"le", 125, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000001u, 0x00000000u},
    {"le", 126, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
    {"lt", 129, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"lt", 130, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"lt", 131, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"lt", 132, 0x00000000u, 0x80000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"lt", 133, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"lt", 134, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"lt", 135, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"lt", 136, 0x00000000u, 0x40000000u, 0x40000000u, 0x00000000u, 0x00000000u},
    {"lt", 137, 0x00000000u, 0x40400000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"lt", 138, 0x00000000u, 0x40400000u, 0x40400000u, 0x00000000u, 0x00000000u},
    {"lt", 139, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"lt", 140, 0x00000000u, 0x7fffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"lt", 141, 0x00000000u, 0xffffffffu, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"lt", 142, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"lt", 143, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"lt", 144, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"lt", 145, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"lt", 146, 0x00000000u, 0x00000000u, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"lt", 147, 0x00000000u, 0x00000000u, 0x7f800000u, 0x00000001u, 0x00000000u},
    {"lt", 148, 0x00000000u, 0x7f800000u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"lt", 149, 0x00000000u, 0x7f800000u, 0x7f800001u, 0x00000001u, 0x00000000u},
    {"lt", 150, 0x00000000u, 0x7f800001u, 0x7f800000u, 0x00000000u, 0x00000000u},
    {"lt", 151, 0x00000000u, 0xff800000u, 0x7f800000u, 0x00000001u, 0x00000000u},
    {"lt", 152, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"lt", 153, 0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
    {"lt", 154, 0x00000000u, 0x3f800000u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"lt", 155, 0x00000000u, 0x3f800000u, 0xbf800000u, 0x00000000u, 0x00000000u},
    {"lt", 156, 0x00000000u, 0x3fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"lt", 157, 0x00000000u, 0x7f800001u, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"lt", 158, 0x00000000u, 0x00000001u, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"lt", 159, 0x00000000u, 0x3f800000u, 0x3fffffffu, 0x00000001u, 0x00000000u},
    {"lt", 160, 0x00000000u, 0x3f800000u, 0x7f800001u, 0x00000001u, 0x00000000u},
    {"lt", 161, 0x00000000u, 0x3f800000u, 0x00000001u, 0x00000000u, 0x00000000u},
    {"lt", 162, 0x00000000u, 0x7fffffffu, 0x3f800000u, 0x00000000u, 0x00000000u},
    {"lt", 163, 0x00000000u, 0xffffffffu, 0x3f800000u, 0x00000001u, 0x00000000u},
    {"lt", 164, 0x00000000u, 0x3f800000u, 0x7fffffffu, 0x00000001u, 0x00000000u},
    {"lt", 165, 0x00000000u, 0x3f800000u, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"lt", 166, 0x00000000u, 0x7fffffffu, 0x7fffffffu, 0x00000000u, 0x00000000u},
    {"lt", 167, 0x00000000u, 0xffffffffu, 0xffffffffu, 0x00000000u, 0x00000000u},
    {"lt", 168, 0x00000000u, 0x00001337u, 0xdeadbeefu, 0x00000000u, 0x00000000u},
};

// 64 rows of ee_fpu/convert.expected: {op, line, acc, fs, ft, want, want_acc}.
const Row kConvert[] = {
    {"cvt.w.s", 3, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 4, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 5, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"cvt.w.s", 6, 0x00000000u, 0x40000000u, 0x00000000u, 0x00000002u, 0x00000000u},
    {"cvt.w.s", 7, 0x00000000u, 0x40400000u, 0x00000000u, 0x00000003u, 0x00000000u},
    {"cvt.w.s", 8, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"cvt.w.s", 9, 0x00000000u, 0xffffffffu, 0x00000000u, 0x80000000u, 0x00000000u},
    {"cvt.w.s", 10, 0x00000000u, 0x7f800000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"cvt.w.s", 11, 0x00000000u, 0xff800000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"cvt.w.s", 12, 0x00000000u, 0x00000005u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 13, 0x00000000u, 0x0000ffffu, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 14, 0x00000000u, 0x4f000000u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"cvt.w.s", 15, 0x00000000u, 0xcf000000u, 0x00000000u, 0x80000000u, 0x00000000u},
    {"cvt.w.s", 16, 0x00000000u, 0x4effffffu, 0x00000000u, 0x7fffff80u, 0x00000000u},
    {"cvt.w.s", 17, 0x00000000u, 0xceffffffu, 0x00000000u, 0x80000080u, 0x00000000u},
    {"cvt.w.s", 18, 0x00000000u, 0x3fbeb852u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"cvt.w.s", 19, 0x00000000u, 0x3fc00000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"cvt.w.s", 20, 0x00000000u, 0x3fc147aeu, 0x00000000u, 0x00000001u, 0x00000000u},
    {"cvt.w.s", 21, 0x00000000u, 0xbfbeb852u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"cvt.w.s", 22, 0x00000000u, 0xbfc00000u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"cvt.w.s", 23, 0x00000000u, 0xbfc147aeu, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"cvt.w.s", 24, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 25, 0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 26, 0x00000000u, 0x3f800000u, 0x00000000u, 0x00000001u, 0x00000000u},
    {"cvt.w.s", 27, 0x00000000u, 0xbf800000u, 0x00000000u, 0xffffffffu, 0x00000000u},
    {"cvt.w.s", 28, 0x00000000u, 0x3fffffffu, 0x00000000u, 0x00000001u, 0x00000000u},
    {"cvt.w.s", 29, 0x00000000u, 0x7f800001u, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"cvt.w.s", 30, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 31, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x7fffffffu, 0x00000000u},
    {"cvt.w.s", 32, 0x00000000u, 0xffffffffu, 0x00000000u, 0x80000000u, 0x00000000u},
    {"cvt.w.s", 33, 0x00000000u, 0x00001337u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.w.s", 34, 0x00000000u, 0xdeadbeefu, 0x00000000u, 0x80000000u, 0x00000000u},
    {"cvt.s.w", 37, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.s.w", 38, 0x00000000u, 0x80000000u, 0x00000000u, 0xcf000000u, 0x00000000u},
    {"cvt.s.w", 39, 0x00000000u, 0x3f800000u, 0x00000000u, 0x4e7e0000u, 0x00000000u},
    {"cvt.s.w", 40, 0x00000000u, 0x40000000u, 0x00000000u, 0x4e800000u, 0x00000000u},
    {"cvt.s.w", 41, 0x00000000u, 0x40400000u, 0x00000000u, 0x4e808000u, 0x00000000u},
    {"cvt.s.w", 42, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x4effffffu, 0x00000000u},
    {"cvt.s.w", 43, 0x00000000u, 0xffffffffu, 0x00000000u, 0xbf800000u, 0x00000000u},
    {"cvt.s.w", 44, 0x00000000u, 0x7f800000u, 0x00000000u, 0x4eff0000u, 0x00000000u},
    {"cvt.s.w", 45, 0x00000000u, 0xff800000u, 0x00000000u, 0xcb000000u, 0x00000000u},
    {"cvt.s.w", 46, 0x00000000u, 0x00000005u, 0x00000000u, 0x40a00000u, 0x00000000u},
    {"cvt.s.w", 47, 0x00000000u, 0x0000ffffu, 0x00000000u, 0x477fff00u, 0x00000000u},
    {"cvt.s.w", 48, 0x00000000u, 0x4f000000u, 0x00000000u, 0x4e9e0000u, 0x00000000u},
    {"cvt.s.w", 49, 0x00000000u, 0xcf000000u, 0x00000000u, 0xce440000u, 0x00000000u},
    {"cvt.s.w", 50, 0x00000000u, 0x4effffffu, 0x00000000u, 0x4e9dffffu, 0x00000000u},
    {"cvt.s.w", 51, 0x00000000u, 0xceffffffu, 0x00000000u, 0xce440000u, 0x00000000u},
    {"cvt.s.w", 52, 0x00000000u, 0x3fbeb852u, 0x00000000u, 0x4e7efae1u, 0x00000000u},
    {"cvt.s.w", 53, 0x00000000u, 0x3fc00000u, 0x00000000u, 0x4e7f0000u, 0x00000000u},
    {"cvt.s.w", 54, 0x00000000u, 0x3fc147aeu, 0x00000000u, 0x4e7f051eu, 0x00000000u},
    {"cvt.s.w", 55, 0x00000000u, 0xbfbeb852u, 0x00000000u, 0xce80828fu, 0x00000000u},
    {"cvt.s.w", 56, 0x00000000u, 0xbfc00000u, 0x00000000u, 0xce808000u, 0x00000000u},
    {"cvt.s.w", 57, 0x00000000u, 0xbfc147aeu, 0x00000000u, 0xce807d70u, 0x00000000u},
    {"cvt.s.w", 58, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {"cvt.s.w", 59, 0x00000000u, 0x80000000u, 0x00000000u, 0xcf000000u, 0x00000000u},
    {"cvt.s.w", 60, 0x00000000u, 0x3f800000u, 0x00000000u, 0x4e7e0000u, 0x00000000u},
    {"cvt.s.w", 61, 0x00000000u, 0xbf800000u, 0x00000000u, 0xce810000u, 0x00000000u},
    {"cvt.s.w", 62, 0x00000000u, 0x3fffffffu, 0x00000000u, 0x4e7fffffu, 0x00000000u},
    {"cvt.s.w", 63, 0x00000000u, 0x7f800001u, 0x00000000u, 0x4eff0000u, 0x00000000u},
    {"cvt.s.w", 64, 0x00000000u, 0x00000001u, 0x00000000u, 0x3f800000u, 0x00000000u},
    {"cvt.s.w", 65, 0x00000000u, 0x7fffffffu, 0x00000000u, 0x4effffffu, 0x00000000u},
    {"cvt.s.w", 66, 0x00000000u, 0xffffffffu, 0x00000000u, 0xbf800000u, 0x00000000u},
    {"cvt.s.w", 67, 0x00000000u, 0x00001337u, 0x00000000u, 0x4599b800u, 0x00000000u},
    {"cvt.s.w", 68, 0x00000000u, 0xdeadbeefu, 0x00000000u, 0xce054904u, 0x00000000u},
};

// ---- op name -> function code (fmt S unless noted) ----
struct OpInfo {
    const char* name;
    u32 fn;
};
constexpr OpInfo kOps[] = {
    {"add", c1::s::ADD},     {"sub", c1::s::SUB},     {"mul", c1::s::MUL},     {"div", c1::s::DIV},
    {"sqrt", c1::s::SQRT},   {"abs", c1::s::ABS},     {"mov", c1::s::MOV},     {"neg", c1::s::NEG},
    {"rsqrt", c1::s::RSQRT}, {"adda", c1::s::ADDA},   {"suba", c1::s::SUBA},   {"mula", c1::s::MULA},
    {"madd", c1::s::MADD},   {"msub", c1::s::MSUB},   {"madda", c1::s::MADDA}, {"msuba", c1::s::MSUBA},
    {"cvt.w.s", c1::s::CVT_W}, {"max", c1::s::MAX},   {"min", c1::s::MIN},     {"f", c1::s::C_F},
    {"eq", c1::s::C_EQ},     {"lt", c1::s::C_LT},     {"le", c1::s::C_LE},     {"cvt.s.w", c1::w::CVT_S},
};
u32 fn_of(const std::string& op) {
    for (const OpInfo& o : kOps) {
        if (op == o.name) return o.fn;
    }
    FAIL("unknown op " << op);
    return 0;
}
bool is(const std::string& op, std::initializer_list<const char*> names) {
    for (const char* n : names) {
        if (op == n) return true;
    }
    return false;
}

// ---- 1. the helpers, composed exactly like the driver's instruction sequence ----
struct Out {
    u32 v;
    u32 acc_print;
};
Out via_helpers(const Row& r, u32& fcr) {
    const std::string op = r.op;
    auto print_acc = [&](u32 acc) { return ops::madd_s(acc, kNegZero, kPosZero, fcr); };
    if (op == "abs") return {ops::abs_s(r.fs), 0};
    if (op == "mov") return {r.fs, 0};
    if (op == "neg") return {ops::neg_s(r.fs), 0};
    if (op == "sqrt") return {ops::sqrt_s(r.fs, fcr), 0};
    if (op == "cvt.w.s") return {ops::cvt_w_s(r.fs), 0};
    if (op == "cvt.s.w") return {ops::cvt_s_w(r.fs), 0};
    if (op == "add") return {ops::add_s(r.fs, r.ft, fcr), 0};
    if (op == "sub") return {ops::sub_s(r.fs, r.ft, fcr), 0};
    if (op == "mul") return {ops::mul_s(r.fs, r.ft, fcr), 0};
    if (op == "div") return {ops::div_s(r.fs, r.ft, fcr), 0};
    if (op == "rsqrt") return {ops::rsqrt_s(r.fs, r.ft, fcr), 0};
    if (op == "max") return {ops::max_s(r.fs, r.ft), 0};
    if (op == "min") return {ops::min_s(r.fs, r.ft), 0};
    if (op == "adda") return {print_acc(ops::add_s(r.fs, r.ft, fcr)), 0};
    if (op == "suba") return {print_acc(ops::sub_s(r.fs, r.ft, fcr)), 0};
    if (op == "mula") return {print_acc(ops::mul_s(r.fs, r.ft, fcr)), 0};
    if (is(op, {"madd", "msub", "madda", "msuba"})) {
        u32 acc = ops::add_s(r.acc, kNegZero, fcr);  // SET_ACC: adda.s a, -0
        if (op == "madd") {
            const u32 fd = ops::madd_s(acc, r.fs, r.ft, fcr);
            return {fd, print_acc(acc)};
        }
        if (op == "msub") {
            const u32 fd = ops::msub_s(acc, r.fs, r.ft, fcr);
            return {fd, print_acc(acc)};
        }
        acc = op == "madda" ? ops::madd_s(acc, r.fs, r.ft, fcr) : ops::msub_s(acc, r.fs, r.ft, fcr);
        return {print_acc(acc), 0};
    }
    if (op == "f") fcr = ops::c_f_s(fcr);
    if (op == "eq") fcr = ops::c_eq_s(fcr, r.fs, r.ft);
    if (op == "lt") fcr = ops::c_lt_s(fcr, r.fs, r.ft);
    if (op == "le") fcr = ops::c_le_s(fcr, r.fs, r.ft);
    return {ops::fpu_cond(fcr) ? 1u : 0u, 0};
}

// ---- 2. the interpreter ----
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
    /// Runs `words` + BREAK; checks the program ran straight to the BREAK (no branch taken).
    void run(const std::vector<u32>& words) {
        u32 at = kBase;
        for (u32 w : words) {
            mem_write32(ctx, at, w);
            at += 4;
        }
        mem_write32(ctx, at, kBreak);
        ps2::interp_run(ctx, 1000);
        CHECK(ctx->exited);
        CHECK(ctx->exit_code == 251);
    }
};

// Register plan of the replays: $f1 = fs, $f2 = ft, $f3 = fd, $f4 = ACC print, $f5 = -0,
// $f6 = +0, $f7 = the value loaded into ACC.
Out via_interp(const Row& r, u32& fcr) {
    const std::string op = r.op;
    const u32 fn = fn_of(op);
    Cpu c;
    c.ctx->fcr31 = fcr;
    c.ctx->fpr[1] = r.fs;
    c.ctx->fpr[2] = r.ft;
    c.ctx->fpr[3] = 0x1337u;  // the drivers' fd garbage
    c.ctx->fpr[5] = kNegZero;
    c.ctx->fpr[6] = kPosZero;
    c.ctx->fpr[7] = r.acc;
    const u32 print = S(c1::s::MADD, 4, 5, 6);
    const u32 set_acc = S(c1::s::ADDA, 0, 7, 5);
    Out o{0, 0};
    if (op == "sqrt") {  // the R5900 reads ft
        c.ctx->fpr[2] = r.fs;
        c.run({S(fn, 3, 0, 2)});
        o.v = c.ctx->fpr[3];
    } else if (op == "cvt.s.w") {
        c.run({Wf(fn, 3, 1)});
        o.v = c.ctx->fpr[3];
    } else if (is(op, {"abs", "mov", "neg", "cvt.w.s", "add", "sub", "mul", "div", "rsqrt", "max", "min"})) {
        c.run({S(fn, 3, 1, 2)});
        o.v = c.ctx->fpr[3];
    } else if (is(op, {"adda", "suba", "mula"})) {
        c.run({S(fn, 0, 1, 2), print});
        o.v = c.ctx->fpr[4];
    } else if (is(op, {"madd", "msub"})) {
        c.run({set_acc, S(fn, 3, 1, 2), print});
        o.v = c.ctx->fpr[3];
        o.acc_print = c.ctx->fpr[4];
    } else if (is(op, {"madda", "msuba"})) {
        c.run({set_acc, S(fn, 0, 1, 2), print});
        o.v = c.ctx->fpr[4];
    } else {  // c.cond.S, then cfc1 $2, $31 like the driver's PRINT_FC
        c.run({S(fn, 0, 1, 2), XFER(c1::CFC1, 2, 31)});
        o.v = (c.ctx->gpr[2].w[0] >> 23) & 1u;
    }
    fcr = c.ctx->fcr31;
    return o;
}

struct Table {
    const char* file;
    const Row* rows;
    std::size_t n;
    std::size_t expect_n;
};
const Table kTables[] = {
    {"arithmetic.expected", kArithmetic, sizeof kArithmetic / sizeof kArithmetic[0], 273},
    {"muldiv.expected", kMuldiv, sizeof kMuldiv / sizeof kMuldiv[0], 344},
    {"sqrt.expected", kSqrt, sizeof kSqrt / sizeof kSqrt[0], 60},
    {"compare.expected", kCompare, sizeof kCompare / sizeof kCompare[0], 160},
    {"convert.expected", kConvert, sizeof kConvert / sizeof kConvert[0], 64},
};
bool has_acc_print(const std::string& op) { return op == "madd" || op == "msub"; }

// ---- 3. the emitter harness: lift `words` (+ jr $ra; nop) and render it ----
Image make_image(u32 vaddr, const std::vector<u32>& words) {
    Image img;
    img.title = "cop1";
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
ir::IrFunction lift_fn(u32 base, std::vector<u32> words, const char* name) {
    words.push_back(0x03E00008u);  // jr $ra
    words.push_back(kNop);
    const Image img = make_image(base, words);
    ir::LiftInput in;
    in.entry = base;
    in.end = base + u32(words.size()) * 4u;
    in.name = name;
    return r5900::lift(img, in, ir::LiftOptions{});
}
std::string emit_words(const std::vector<u32>& words) {
    const ir::IrFunction fn = lift_fn(0x00300000u, words, "cop1_fn");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    return emit::emit_function_text(fn);
}
bool has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }

/// ps2sdk printf("%f") of a float result, for the fcr.expected "result = ..." lines.
std::string printf_f(u32 bits) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%f", double(std::bit_cast<float>(bits)));
    return buf;
}
/// "NaN" in the recordings: exponent 0xFF with a nonzero mantissa (ps2sdk printf).
bool prints_nan(u32 bits) { return ((bits >> 23) & 0xFFu) == 0xFFu && (bits & 0x7FFFFFu) != 0; }

}  // namespace

// =========================================================================== hardware vectors

TEST_CASE("cop1: every ee_fpu arithmetic/muldiv/sqrt/compare/convert row is embedded") {
    std::size_t total = 0;
    for (const Table& t : kTables) {
        INFO(t.file);
        CHECK(t.n == t.expect_n);
        total += t.n;
    }
    CHECK(total == 901);
}

TEST_CASE("cop1: hardware vectors through the ops helpers") {
    for (const Table& t : kTables) {
        std::size_t match = 0;
        for (std::size_t i = 0; i < t.n; ++i) {
            const Row& r = t.rows[i];
            INFO(t.file, ":", r.line, " ", r.op);
            u32 fcr = 0;
            const Out o = via_helpers(r, fcr);
            CHECK(o.v == r.want);
            if (has_acc_print(r.op)) CHECK(o.acc_print == r.want_acc);
            if (o.v == r.want && (!has_acc_print(r.op) || o.acc_print == r.want_acc)) ++match;
        }
        const std::string summary = std::string(t.file) + ": " + std::to_string(match) + "/" + std::to_string(t.n) +
                                    " rows match via the helpers";
        MESSAGE(summary);
    }
}

TEST_CASE("cop1: hardware vectors through the interpreter (and FCR31 parity with the helpers)") {
    for (const Table& t : kTables) {
        std::size_t match = 0;
        for (std::size_t i = 0; i < t.n; ++i) {
            const Row& r = t.rows[i];
            INFO(t.file, ":", r.line, " ", r.op);
            u32 fcr_i = 0;
            u32 fcr_h = 0;
            const Out o = via_interp(r, fcr_i);
            (void)via_helpers(r, fcr_h);
            CHECK(o.v == r.want);
            if (has_acc_print(r.op)) CHECK(o.acc_print == r.want_acc);
            CHECK(fcr_i == fcr_h);
            if (o.v == r.want && (!has_acc_print(r.op) || o.acc_print == r.want_acc)) ++match;
        }
        const std::string summary = std::string(t.file) + ": " + std::to_string(match) + "/" + std::to_string(t.n) +
                                    " rows match via the interpreter";
        MESSAGE(summary);
    }
}

TEST_CASE("cop1: fcr.expected -- FCR0, FCR31 writable bits, CFC1 register aliasing") {
    Cpu c;
    // "Initial": fcr0..fcr15 read FCR0, fcr16..fcr31 read FCR31.
    std::vector<u32> prog;
    for (u32 r = 0; r < 32; ++r) prog.push_back(XFER(c1::CFC1, 8 + (r % 16), r));  // $8..$23
    // Two halves so every read lands in a distinct register: first 0..15, then 16..31.
    c.run(std::vector<u32>(prog.begin(), prog.begin() + 16));
    for (u32 r = 0; r < 16; ++r) CHECK(c.ctx->gpr[8 + r].d[0] == 0x00002e30u);
    Cpu c2;
    c2.run(std::vector<u32>(prog.begin() + 16, prog.end()));
    for (u32 r = 0; r < 16; ++r) CHECK(c2.ctx->gpr[8 + r].d[0] == 0x01000001u);

    // Each ctc1 write followed by cfc1 of $0 and $31 (value, fcr0 read, fcr31 read).
    struct W {
        const char* what;
        u32 reg;
        u32 value;
        u32 fcr31;
    };
    const W writes[] = {
        {"Update fcr0", 0, 0xDEADBEEFu, 0x01000001u},
        {"Update rounding mode (RM)", 31, 0x00000003u, 0x01000001u},
        {"Update flags", 31, 0x0000007Cu, 0x01000079u},
        {"Update enables", 31, 0x00000F80u, 0x01000001u},
        {"Update cause", 31, 0x0001F000u, 0x0101c001u},
        {"Update unimplemented (E)", 31, 0x00020000u, 0x01020001u},
        {"Update flushing (FS)", 31, 0x01000000u, 0x01000001u},
        {"Update flushing (FO)", 31, 0x00400000u, 0x01000001u},
        {"Update flushing (FN)", 31, 0x00200000u, 0x01000001u},
        {"Update FCC", 31, 0x00800000u, 0x01800001u},
        {"Update FCC1-7", 31, 0xFE000000u, 0x01000001u},
        {"Update unknown", 31, 0x001C0000u, 0x01000001u},
    };
    Cpu k;
    for (const W& w : writes) {
        INFO(w.what);
        k.ctx->exited = false;
        k.ctx->pc = kBase;
        k.ctx->gpr[2].d[0] = w.value;
        k.run({XFER(c1::CTC1, 2, w.reg), XFER(c1::CFC1, 3, 0), XFER(c1::CFC1, 4, 31), XFER(c1::CFC1, 5, 20)});
        CHECK(k.ctx->gpr[3].d[0] == 0x00002e30u);
        CHECK(k.ctx->gpr[4].d[0] == w.fcr31);
        CHECK(k.ctx->gpr[5].d[0] == w.fcr31);  // "All regs": fcr16..30 alias FCR31
        CHECK(ops::cfc1(ops::ctc1(0, w.reg, w.value), 31) == w.fcr31);
    }
}

TEST_CASE("cop1: fcr.expected flag situations (cause + sticky bits, results)") {
    struct F {
        const char* what;
        std::vector<u32> prog;  // result in $f0
        u32 fcr31;
        const char* printed;   // printf("%f") of the result, "NaN" for exponent-0xFF values
    };
    const F cases[] = {
        {"sqrt(-1)", {LUI(2, 0xBF80), XFER(c1::MTC1, 2, 0), kNop, S(c1::s::SQRT, 0, 0, 0)}, 0x01020041u, "1.000000"},
        {"Divide zero by zero", {XFER(c1::MTC1, 0, 0), kNop, S(c1::s::DIV, 0, 0, 0)}, 0x01020041u, "NaN"},
        {"Divide one by zero",
         {LUI(2, 0x3F80), XFER(c1::MTC1, 2, 1), XFER(c1::MTC1, 0, 0), kNop, S(c1::s::DIV, 0, 1, 0)},
         0x01010021u,
         "NaN"},
        {"NAN math", {LUI(2, 0x7F80), ORI(2, 2, 1), XFER(c1::MTC1, 2, 0), kNop, S(c1::s::ADD, 0, 0, 0)}, 0x01008011u, "NaN"},
        {"Overflow", {LUI(2, 0x7F7F), ORI(2, 2, 0xFFFF), XFER(c1::MTC1, 2, 0), kNop, S(c1::s::MUL, 0, 0, 0)}, 0x01008011u, "NaN"},
        {"Underflow",
         {LUI(2, 0x0080), XFER(c1::MTC1, 2, 1), LUI(2, 0x4040), XFER(c1::MTC1, 2, 0), kNop, S(c1::s::DIV, 0, 1, 0)},
         0x01000001u,
         "0.000000"},
        {"Inexact",
         {LUI(2, 0x3F80), XFER(c1::MTC1, 2, 1), LUI(2, 0x4040), ORI(2, 2, 0xFFFF), XFER(c1::MTC1, 2, 0), kNop,
          S(c1::s::DIV, 0, 1, 0)},
         0x01000001u,
         "0.331606"},
    };
    for (const F& f : cases) {
        INFO(f.what);
        Cpu c;
        std::vector<u32> prog = {XFER(c1::CTC1, 0, 31)};  // updatefcr31(0)
        prog.insert(prog.end(), f.prog.begin(), f.prog.end());
        prog.push_back(XFER(c1::CFC1, 3, 31));
        c.run(prog);
        CHECK(c.ctx->gpr[3].d[0] == f.fcr31);
        const u32 res = c.ctx->fpr[0];
        if (std::string(f.printed) == "NaN") {
            CHECK(prints_nan(res));
        } else {
            CHECK(printf_f(res) == f.printed);
        }
    }
}

TEST_CASE("cop1: transfer.expected -- lwc1/swc1 addressing, mfc1/cfc1 sign extension, mtc1/ctc1") {
    // lwc1 +0 / +4 / -4 from &CF_PATTERN[1][0] (the recorded words are the memory contents).
    const u32 base = 0x00200010u;
    Cpu c;
    mem_write32(c.ctx, base - 4, 0x4f40de13u);
    mem_write32(c.ctx, base, 0x4e0d159eu);
    mem_write32(c.ctx, base + 4, 0x4f2bcdefu);
    c.ctx->gpr[4].d[0] = base;
    c.run({LWC1(1, 4, 0), LWC1(2, 4, 4), LWC1(3, 4, -4)});
    CHECK(c.ctx->fpr[1] == 0x4e0d159eu);
    CHECK(c.ctx->fpr[2] == 0x4f2bcdefu);
    CHECK(c.ctx->fpr[3] == 0x4f40de13u);

    // swc1 +0 / +4 / -4 of 0x3F800001 and of CF_GARBAGE1 (0x00001337).
    for (const u32 v : {0x3F800001u, 0x00001337u}) {
        for (const s32 off : {0, 4, -4}) {
            INFO("swc1 ", v, " ", off);
            Cpu s;
            s.ctx->fpr[1] = v;
            s.ctx->gpr[4].d[0] = base;
            s.run({SWC1(1, 4, off)});
            CHECK(mem_read32(s.ctx, base + u32(off)) == v);
        }
    }

    // cfc1: "12345678 12345678 00000000 01000001" -- upper doubleword kept, low 64 = sext(FCR31).
    Cpu x;
    x.ctx->gpr[2].d[1] = 0x1234567812345678ull;
    x.ctx->gpr[2].d[0] = 0x1234567812345678ull;
    x.run({XFER(c1::CFC1, 2, 31), XFER(c1::CFC1, 0, 31)});
    CHECK(x.ctx->gpr[2].d[1] == 0x1234567812345678ull);
    CHECK(x.ctx->gpr[2].d[0] == 0x0000000001000001ull);
    CHECK(x.ctx->gpr[0].d[0] == 0u);  // "cfc1 -> $0: 00000000 ..."
    CHECK(x.ctx->gpr[0].d[1] == 0u);

    // ctc1 of all ones then cfc1: "ffffffff ffffffff 00000000 0183c079".
    Cpu t;
    t.ctx->gpr[2].d[1] = 0xFFFFFFFFFFFFFFFFull;
    t.ctx->gpr[2].d[0] = 0xFFFFFFFFFFFFFFFFull;
    t.run({XFER(c1::CTC1, 2, 31), XFER(c1::CFC1, 2, 31)});
    CHECK(t.ctx->gpr[2].d[1] == 0xFFFFFFFFFFFFFFFFull);
    CHECK(t.ctx->gpr[2].d[0] == 0x000000000183c079ull);

    // mfc1 negative / positive / -> $0.
    Cpu m;
    m.ctx->fpr[1] = 0xbf800000u;
    m.ctx->fpr[2] = 0x3f800000u;
    m.ctx->gpr[2].d[1] = m.ctx->gpr[2].d[0] = 0x80F0000F80F0000Full;
    m.ctx->gpr[3].d[1] = m.ctx->gpr[3].d[0] = 0x00F0000F00F0000Full;
    m.run({XFER(c1::MFC1, 2, 1), XFER(c1::MFC1, 3, 2), XFER(c1::MFC1, 0, 2)});
    CHECK(m.ctx->gpr[2].d[1] == 0x80f0000f80f0000full);
    CHECK(m.ctx->gpr[2].d[0] == 0xffffffffbf800000ull);
    CHECK(m.ctx->gpr[3].d[1] == 0x00f0000f00f0000full);
    CHECK(m.ctx->gpr[3].d[0] == 0x000000003f800000ull);
    CHECK(m.ctx->gpr[0].d[0] == 0u);

    // mtc1 negative: "80f0000f"; mtc1 positive: rt = 0xFFFFFFFF00F0000F -> "00f0000f".
    Cpu n;
    n.ctx->gpr[2].d[1] = n.ctx->gpr[2].d[0] = 0x80F0000F80F0000Full;
    n.ctx->gpr[3].d[1] = n.ctx->gpr[3].d[0] = 0xFFFFFFFF00F0000Full;
    n.run({XFER(c1::MTC1, 2, 1), XFER(c1::MTC1, 3, 2)});
    CHECK(n.ctx->fpr[1] == 0x80f0000fu);
    CHECK(n.ctx->fpr[2] == 0x00f0000fu);
}

TEST_CASE("cop1: branch.expected -- bc1f/bc1fl/bc1t/bc1tl followed/skipped, delay slot, no link") {
    // Each: {how C is set} then the driver's BO_ shape:
    //   bc1x L_branch ; ori $2,$2,4 (slot) ; beq $0,$0,L_skip ; nop ; L_branch: ori $2,$2,1 ;
    //   L_skip: (BREAK)
    struct B {
        const char* name;
        u32 cond;
        const char* rows[4];  // results for C=1, C=0, after c.eq (true), after c.f (false)
    };
    const B ops_[] = {
        {"bc1f", c1::BC1F, {"skipped, ran delay slot", "followed, ran delay slot", "skipped, ran delay slot", "followed, ran delay slot"}},
        {"bc1fl", c1::BC1FL, {"skipped, skipped delay slot", "followed, ran delay slot", "skipped, skipped delay slot", "followed, ran delay slot"}},
        {"bc1t", c1::BC1T, {"followed, ran delay slot", "skipped, ran delay slot", "followed, ran delay slot", "skipped, ran delay slot"}},
        {"bc1tl", c1::BC1TL, {"followed, ran delay slot", "skipped, skipped delay slot", "followed, ran delay slot", "skipped, skipped delay slot"}},
    };
    for (const B& b : ops_) {
        for (int k = 0; k < 4; ++k) {
            INFO(b.name, " case ", k);
            Cpu c;
            c.ctx->gpr[31].d[0] = 0x00ABCDEFu;
            std::vector<u32> prog;
            if (k == 0 || k == 1) {  // SET_FC_I: read-modify-write FCR31 bit 23 via cfc1/ctc1
                c.ctx->gpr[9].d[0] = ~(1u << 23);
                c.ctx->gpr[10].d[0] = u32(k == 0 ? 1 : 0) << 23;
                prog = {XFER(c1::CFC1, 14, 31), mk_rtype(opc::SPECIAL, 14, 9, 14, 0, sp::AND),
                        mk_rtype(opc::SPECIAL, 14, 10, 14, 0, sp::OR), XFER(c1::CTC1, 14, 31)};
            } else {
                prog = {S(k == 2 ? c1::s::C_EQ : c1::s::C_F, 0, 0, 0)};
            }
            prog.insert(prog.end(), {LUI(2, 0), BC1(b.cond, 3), ORI(2, 2, 4), BEQ(0, 0, 2), kNop, ORI(2, 2, 1)});
            c.run(prog);
            const u32 res = c.ctx->gpr[2].w[0];
            const std::string got = std::string((res & 1u) ? "followed" : "skipped") + ", " +
                                    ((res & 4u) ? "ran delay slot" : "skipped delay slot");
            CHECK(got == b.rows[k]);
            CHECK(c.ctx->gpr[31].d[0] == 0x00ABCDEFu);  // "ignored ra"
        }
    }
}

// ============================================================================== emitter parity

TEST_CASE("cop1: the emitter calls the interpreter's helper with the same operands, in order") {
    struct E {
        u32 word;
        const char* want;
    };
    const E rows[] = {
        {S(c1::s::ADD, 3, 1, 2), "ctx->fpr[3] = ops::add_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::SUB, 3, 1, 2), "ctx->fpr[3] = ops::sub_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::MUL, 3, 1, 2), "ctx->fpr[3] = ops::mul_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::DIV, 3, 1, 2), "ctx->fpr[3] = ops::div_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::RSQRT, 3, 1, 2), "ctx->fpr[3] = ops::rsqrt_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::SQRT, 3, 0, 2), "ctx->fpr[3] = ops::sqrt_s(ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::ABS, 3, 1, 0), "ctx->fpr[3] = ops::abs_s(ctx->fpr[1]);"},
        {S(c1::s::MOV, 3, 1, 0), "ctx->fpr[3] = ctx->fpr[1];"},
        {S(c1::s::NEG, 3, 1, 0), "ctx->fpr[3] = ops::neg_s(ctx->fpr[1]);"},
        {S(c1::s::ADDA, 0, 1, 2), "ctx->acc = ops::add_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::SUBA, 0, 1, 2), "ctx->acc = ops::sub_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::MULA, 0, 1, 2), "ctx->acc = ops::mul_s(ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::MADD, 3, 1, 2), "ctx->fpr[3] = ops::madd_s(ctx->acc, ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::MSUB, 3, 1, 2), "ctx->fpr[3] = ops::msub_s(ctx->acc, ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::MADDA, 0, 1, 2), "ctx->acc = ops::madd_s(ctx->acc, ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::MSUBA, 0, 1, 2), "ctx->acc = ops::msub_s(ctx->acc, ctx->fpr[1], ctx->fpr[2], ctx->fcr31);"},
        {S(c1::s::CVT_W, 3, 1, 0), "ctx->fpr[3] = ops::cvt_w_s(ctx->fpr[1]);"},
        {Wf(c1::w::CVT_S, 3, 1), "ctx->fpr[3] = ops::cvt_s_w(ctx->fpr[1]);"},
        {S(c1::s::MAX, 3, 1, 2), "ctx->fpr[3] = ops::max_s(ctx->fpr[1], ctx->fpr[2]);"},
        {S(c1::s::MIN, 3, 1, 2), "ctx->fpr[3] = ops::min_s(ctx->fpr[1], ctx->fpr[2]);"},
        {S(c1::s::C_F, 0, 1, 2), "ctx->fcr31 = ops::c_f_s(ctx->fcr31);"},
        {S(c1::s::C_EQ, 0, 1, 2), "ctx->fcr31 = ops::c_eq_s(ctx->fcr31, ctx->fpr[1], ctx->fpr[2]);"},
        {S(c1::s::C_LT, 0, 1, 2), "ctx->fcr31 = ops::c_lt_s(ctx->fcr31, ctx->fpr[1], ctx->fpr[2]);"},
        {S(c1::s::C_LE, 0, 1, 2), "ctx->fcr31 = ops::c_le_s(ctx->fcr31, ctx->fpr[1], ctx->fpr[2]);"},
        {XFER(c1::MFC1, 2, 1), "ctx->gpr[2].d[0] = ops::sext32(ctx->fpr[1]);"},
        {XFER(c1::MTC1, 2, 1), "ctx->fpr[1] = u32(ctx->gpr[2].d[0]);"},
        {XFER(c1::CFC1, 2, 31), "ctx->gpr[2].d[0] = ops::sext32(ops::cfc1(ctx->fcr31, 31u));"},
        {XFER(c1::CTC1, 2, 31), "ctx->fcr31 = ops::ctc1(ctx->fcr31, 31u, u32(ctx->gpr[2].d[0]));"},
        {LWC1(1, 4, 8), "ctx->fpr[1] = rt::mem_read32(ctx, ea, 1u);"},  // + the block's cycles so far (#61)
        {SWC1(1, 4, -8), "rt::mem_write32(ctx, ea, ctx->fpr[1], 1u);"},
    };
    for (const E& e : rows) {
        INFO(e.want);
        const std::string text = emit_words({e.word});
        INFO(text);
        CHECK(has(text, e.want));
        CHECK(!has(text, "RECOMP_RETURN_TO(ctx, 0x00300000u)"));  // translated, not handed over
        CHECK(!has(text, "hand over to the interpreter"));
    }
    CHECK(has(emit_words({LWC1(1, 4, 8)}), "const u32 ea = u32(ctx->gpr[4].d[0]) + 8u;"));
    const std::string sw = emit_words({SWC1(1, 4, -8)});
    CHECK(has(sw, "const u32 ea = u32(ctx->gpr[4].d[0]) + u32(-8);"));
    CHECK(has(sw, "if (ctx->exited || ctx->cycles + 3u > ctx->next_event) {"));  // exit port, or an event due in the block: swc1 + jr + slot (#61, #68)
    // MFC1/CFC1 to $zero: the write is dropped.
    CHECK(has(emit_words({XFER(c1::MFC1, 0, 1)}), "// write to $zero dropped"));
    CHECK(has(emit_words({XFER(c1::CFC1, 0, 31)}), "// write to $zero dropped"));
}

TEST_CASE("cop1: BC1 branches translate (condition read before the slot), a COP1 slot too") {
    // bc1t +2 ; nop ; addiu $2,$2,1 ; (jr $ra ; nop)
    const u32 addiu = mk_itype(opc::ADDIU, 2, 2, 1);
    for (const u32 cond : {c1::BC1F, c1::BC1T, c1::BC1FL, c1::BC1TL}) {
        INFO("bc1 cond ", cond);
        const std::string text = emit_words({BC1(cond, 2), kNop, addiu});
        const bool neg = cond == c1::BC1F || cond == c1::BC1FL;
        CHECK(has(text, neg ? "const bool cond = !ops::fpu_cond(ctx->fcr31);" : "const bool cond = ops::fpu_cond(ctx->fcr31);"));
        CHECK(!has(text, "hand over to the interpreter"));
        CHECK(has(text, "goto B_0030000c;"));
        const bool likely = cond == c1::BC1FL || cond == c1::BC1TL;
        CHECK(has(text, "not taken: the delay slot is annulled") == likely);
    }
    // A COP1 instruction in the slot is emitted inside the branch, after the condition.
    const std::string slot = emit_words({BC1(c1::BC1T, 2), S(c1::s::C_F, 0, 0, 0), addiu});
    const std::size_t at_cond = slot.find("const bool cond = ops::fpu_cond(ctx->fcr31);");
    const std::size_t at_slot = slot.find("ctx->fcr31 = ops::c_f_s(ctx->fcr31);");
    REQUIRE(at_cond != std::string::npos);
    REQUIRE(at_slot != std::string::npos);
    CHECK(at_cond < at_slot);
    CHECK(!has(slot, "hand over to the interpreter"));
    // Same thing in the interpreter: c.f in the slot of a taken bc1t does not un-take it.
    Cpu c;
    c.run({S(c1::s::C_EQ, 0, 0, 0), mk_itype(opc::LUI, 0, 2, 0), BC1(c1::BC1T, 3), S(c1::s::C_F, 0, 0, 0),
           BEQ(0, 0, 2), kNop, ORI(2, 2, 1)});
    CHECK(c.ctx->gpr[2].d[0] == 1u);
    CHECK(!ops::fpu_cond(c.ctx->fcr31));
}

TEST_CASE("cop1: a function with every COP1 op and BC1 form compiles under -Wall -Wextra -Werror") {
    std::vector<u32> words;
    for (const OpInfo& o : kOps) {
        if (std::string(o.name) == "cvt.s.w") {
            words.push_back(Wf(o.fn, 3, 1));
        } else {
            words.push_back(S(o.fn, 3, 1, 2));
        }
    }
    for (const u32 w : {XFER(c1::MFC1, 2, 1), XFER(c1::MTC1, 2, 1), XFER(c1::CFC1, 2, 31), XFER(c1::CTC1, 2, 31),
                        XFER(c1::MFC1, 0, 1), LWC1(1, 4, 8), SWC1(1, 4, -8)}) {
        words.push_back(w);
    }
    for (const u32 cond : {c1::BC1F, c1::BC1T, c1::BC1FL, c1::BC1TL}) {
        words.push_back(BC1(cond, 2));
        words.push_back(S(c1::s::ADD, 3, 1, 2));  // COP1 in the slot
        words.push_back(mk_itype(opc::ADDIU, 2, 2, 1));
    }
    const u32 base = 0x00300000u;
    const ir::IrFunction fn = lift_fn(base, words, "cop1_every_op");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    words.push_back(0x03E00008u);
    words.push_back(kNop);
    const Image img = make_image(base, words);

    const fs::path dir = fs::temp_directory_path() / "recomp_cop1_test_compile";
    fs::remove_all(dir);
    fs::create_directories(dir);
    emit::EmitOptions opts;
    opts.out_dir = dir;
    const emit::EmitResult res = emit::emit(img, {fn}, opts);
    REQUIRE_MESSAGE(res.ok, res.error);
    const char* cxx_env = std::getenv("CXX");
    const std::string cxx = (cxx_env && *cxx_env) ? cxx_env : "c++";
    const std::string root = RECOMP_SOURCE_DIR.string();
    std::string cmd = cxx + " -std=c++20 -fsyntax-only -Wall -Wextra -Werror -I\"" + root + "/runtime/include\" -I\"" + root +
                      "/platforms/ps2/include\" -I\"" + root + "/src\"";
    for (const fs::path& tu : res.tus) cmd += " \"" + tu.string() + "\"";
    const int rc = std::system(cmd.c_str());
    CHECK_MESSAGE(rc == 0, ("host compile of the emitted COP1 TU failed (rc=" + std::to_string(rc) + "): " + cmd));
    if (rc == 0) fs::remove_all(dir);
}

// ====================================================================== hand-derived edges

TEST_CASE("cop1: FCR31 cause bits are rewritten per op, sticky bits accumulate") {
    // UNVERIFIED policy (r5900_ops.h): O/U cause rewritten by the add/mul family, D/I by the
    // divide family; sticky bits only set. Pinned here so a change is deliberate.
    u32 fcr = 0;
    (void)ops::mul_s(0x7F7FFFFFu, 0x7F7FFFFFu, fcr);  // overflow
    CHECK(fcr == (ops::kFcr31CauseO | ops::kFcr31StickyO));
    (void)ops::add_s(0x3F800000u, 0x3F800000u, fcr);  // clean add clears O cause, keeps SO
    CHECK(fcr == ops::kFcr31StickyO);
    (void)ops::div_s(0x3F800000u, 0u, fcr);  // 1/0
    CHECK(fcr == (ops::kFcr31StickyO | ops::kFcr31CauseD | ops::kFcr31StickyD));
    (void)ops::add_s(0x7F7FFFFFu, 0x7F7FFFFFu, fcr);  // add family leaves D alone
    CHECK((fcr & ops::kFcr31CauseD) != 0);
    (void)ops::sqrt_s(0x40800000u, fcr);  // clean sqrt clears D/I cause
    CHECK((fcr & (ops::kFcr31CauseD | ops::kFcr31CauseI)) == 0);
    CHECK((fcr & ops::kFcr31StickyD) != 0);
    // C.cond touches only bit 23; the fixed bits appear on read.
    CHECK(ops::c_eq_s(0, 0x3F800000u, 0x3F800000u) == ops::kFcr31C);
    CHECK(ops::cfc1(0, 31) == 0x01000001u);
    CHECK(ops::cfc1(0, 5) == 0x00002E30u);
}
