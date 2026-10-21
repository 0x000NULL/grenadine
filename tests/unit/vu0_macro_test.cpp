// COP2 = VU0 macro mode (M1.7), checked three ways, like mmi_test.cpp and cop1_test.cpp:
//   1. the ps2::ops COP2 helpers directly (platforms/ps2/include/ps2/r5900_ops.h),
//   2. the fallback interpreter executing the instruction sequence the driver used,
//   3. the emitter: the generated C++ for each op calls the same helper with the same operands
//      in the same order as the interpreter (parity by construction), and a function holding
//      every COP2 macro op and BC2 form compiles under -Wall -Wextra -Werror.
//
// Vector provenance. Every hardware row below is a line of the ps2autotests conformance target's
// real-hardware recordings (third_party/ps2autotests, ISC, see TARGETS.md / LICENSES.md):
//   - tests/cpu/vu0_macro/integer.expected: ALL 106 rows (VIADD/VIADDI/VIAND/VIOR/VISUB), table
//     generated from the .expected text; operands are the driver's decimal values or its CVI_*
//     constants (VU0 data memory words, integer.cpp setup_vi_constants).
//   - tests/cpu/vu0_macro/transfer.expected: all 30 rows as programs (LQC2/SQC2, CFC2/CTC2 of
//     every control register the driver prints, QMFC2/QMTC2, vf0/$0 targets); the TPC row runs
//     a VU0 micro program (VCALLMS), which is M5: replayed as "stops loudly".
//   - tests/vu/lower/random.expected (all 40 register lines: RINIT/RXOR/RNEXT/RGET), the 14
//     "Basic test" rows of tests/vu/upper/clip.expected and the settled FDIV results of
//     tests/vu/lower/fdivdelay.expected: those drivers run the same operations in VU micro mode;
//     replayed here as the macro-mode instructions. Their pipeline-timing rows (clip "Multi",
//     fdivdelay "delayed"/"stalled") are micro-mode timing and not replayed.
// No vu0_macro recording holds a float FMAC result, so the FMAC/flag rules are pinned below as
// hand-derived UNVERIFIED policy (r5900_ops.h COP2 header), not hardware.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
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
namespace c2 = ps2::ee::opc::cop2;
namespace s1 = ps2::ee::opc::cop2::s1;
namespace s2 = ps2::ee::opc::cop2::s2;

constexpr u32 kBase = 0x00100000u;
constexpr u32 kBreak = mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK);
constexpr u32 kNop = 0u;

// ---- encoders (COP2 macro layout: bit 25 set, dest 24..21, ft 20..16, fs 15..11, fd 10..6) ----
/// special1: `fn.dest fd, fs, ft` (integer forms: id = fd, is = fs, it = ft).
constexpr u32 S1(u32 fn, u32 dest, u32 ft, u32 fs, u32 fd) { return mk_rtype(opc::COP2, 0x10u | dest, ft, fs, fd, fn); }
/// special2: index = fd << 2 | funct & 3, funct = 0x3C..0x3F.
constexpr u32 S2(u32 idx, u32 dest, u32 ft, u32 fs) {
    return mk_rtype(opc::COP2, 0x10u | dest, ft, fs, idx >> 2, 0x3Cu | (idx & 3u));
}
/// VDIV/VSQRT/VRSQRT: ftf in bits 24..23, fsf in bits 22..21 (the dest field's position).
constexpr u32 FDIV(u32 idx, u32 fs, u32 fsf, u32 ft, u32 ftf) { return S2(idx, (ftf << 2) | fsf, ft, fs); }
/// VIADDI it, is, imm5.
constexpr u32 VIADDI(u32 it, u32 is, s32 imm) { return mk_rtype(opc::COP2, 0x10u, it, is, u32(imm) & 31u, s1::VIADDI); }
/// VIADD/VISUB/VIAND/VIOR id, is, it.
constexpr u32 VI(u32 fn, u32 id, u32 is, u32 it) { return S1(fn, 0, it, is, id); }
/// QMFC2/CFC2/QMTC2/CTC2 rt, reg (+ the .I interlock bit).
constexpr u32 XFER(u32 sub, u32 rt, u32 reg, bool interlock = false) {
    return mk_rtype(opc::COP2, sub, rt, reg, 0, 0) | (interlock ? 1u : 0u);
}
constexpr u32 LQC2(u32 ft, u32 base, s32 off) { return mk_itype(opc::LQC2, base, ft, off); }
constexpr u32 SQC2(u32 ft, u32 base, s32 off) { return mk_itype(opc::SQC2, base, ft, off); }
constexpr u32 BC2(u32 cond, s32 off) { return mk_itype(opc::COP2, c2::BC2, cond, off); }
constexpr u32 LUI(u32 rt, u32 imm) { return mk_itype(opc::LUI, 0, rt, s32(imm)); }
constexpr u32 ORI(u32 rt, u32 rs, u32 imm) { return mk_itype(opc::ORI, rs, rt, s32(imm)); }
constexpr u32 ADDIU(u32 rt, u32 rs, s32 imm) { return mk_itype(opc::ADDIU, rs, rt, imm); }
constexpr u32 BEQ(u32 rs, u32 rt, s32 off) { return mk_itype(opc::BEQ, rs, rt, off); }
constexpr u32 kVnop = S2(s2::VNOP, 0, 0, 0);
constexpr u32 kVcallms0 = S1(s1::VCALLMS, 0, 0, 0, 0);

// Encoding anchors: words produced by the ps2dev GNU assembler (mips64r5900el-ps2-elf-as, the
// public toolchain) for the operand layouts the decode table had flagged UNVERIFIED. They match
// tests/unit/support/r5900_vectors.inc, so the decoder's layout is confirmed, not changed.
static_assert(FDIV(s2::VDIV, 2, 1, 3, 2) == 0x4B2313BCu);    // vdiv $Q,$vf2y,$vf3z
static_assert(FDIV(s2::VSQRT, 0, 1, 3, 3) == 0x4BA303BDu);   // vsqrt $Q,$vf3w (gas sets fsf=1: ignored)
static_assert(FDIV(s2::VRSQRT, 2, 0, 3, 0) == 0x4A0313BEu);  // vrsqrt $Q,$vf2x,$vf3x
static_assert(S2(s2::VSQI, 0xF, 3, 2) == 0x4BE3137Du);        // vsqi.xyzw $vf2,($vi3++)
static_assert(S2(s2::VSQD, 0xF, 3, 2) == 0x4BE3137Fu);        // vsqd.xyzw $vf2,(--$vi3)
static_assert(S2(s2::VLQI, 0xF, 3, 2) == 0x4BE3137Cu);        // vlqi.xyzw $vf3,($vi2++)
static_assert(S2(s2::VMTIR, 2, 3, 2) == 0x4A4313FCu);         // vmtir $vi3,$vf2z
static_assert(S2(s2::VMFIR, 0xF, 3, 2) == 0x4BE313FDu);       // vmfir.xyzw $vf3,$vi2
static_assert(S2(s2::VILWR, 8, 3, 2) == 0x4B0313FEu);         // vilwr.x $vi3,($vi2)
static_assert(S1(s1::VCALLMS, 0, 0, 8, 0) == 0x4A004038u);    // vcallms 0x800 (imm15 = 0x100)
static_assert(S1(s1::VCALLMSR, 0, 0, 27, 0) == 0x4A00D839u);  // vcallmsr $vi27
static_assert(VIADDI(3, 2, -1) == 0x4A0317F2u);               // viaddi $vi3,$vi2,-1
static_assert(S2(s2::VCLIP, 0xE, 3, 2) == 0x4BC311FFu);       // vclipw.xyz $vf2,$vf3w
static_assert(S2(s2::VRXOR, 1, 0, 2) == 0x4A20143Fu);         // vrxor $R,$vf2y
static_assert(S1(s1::VOPMSUB, 0xE, 3, 2, 1) == 0x4BC3106Eu);  // vopmsub.xyz $vf1,$vf2,$vf3
static_assert(XFER(c2::QMFC2, 2, 1, true) == 0x48220801u);    // qmfc2.i v0,$vf1
static_assert(XFER(c2::CTC2, 2, 1, true) == 0x48C20801u);     // ctc2.i v0,$vi1

u128 W(u32 x, u32 y, u32 z, u32 w) {
    u128 v;
    v.w[0] = x;
    v.w[1] = y;
    v.w[2] = z;
    v.w[3] = w;
    return v;
}
bool same(const u128& a, const u128& b) { return a.d[0] == b.d[0] && a.d[1] == b.d[1]; }
std::string hex(const u128& v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%08x %08x %08x %08x", v.w[3], v.w[2], v.w[1], v.w[0]);
    return buf;
}

// ---- the interpreter harness ----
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
    /// Runs `words` + BREAK from kBase; checks the program ran to the BREAK.
    void run(const std::vector<u32>& words) {
        ctx->exited = false;
        ctx->pc = kBase;
        u32 at = kBase;
        for (u32 w : words) {
            mem_write32(ctx, at, w);
            at += 4;
        }
        mem_write32(ctx, at, kBreak);
        ps2::interp_run(ctx, 10000);
        CHECK(ctx->exited);
        CHECK(ctx->exit_code == 251);
    }
};

// ============================================================ integer.expected (all 106 rows)
enum class Kind { Reg, Mem, Zero };
struct IRow {
    const char* op;
    int line;
    Kind kind;
    s32 s;  // Reg: the value SET_VI loads; Mem: CVI_* word index into VU0 data memory
    s32 t;  // Reg: value; Mem: CVI_* index (VDDD) or the imm5 (VIADDI)
    u32 want;
    bool noflags;
};
// CVI_* constants: word index into VU0 data memory and the four words stored there.
enum : s32 {
    kCZero = 0x00, kCS16Max = 0x10, kCS16Min = 0x20, kCS32Max = 0x30, kCS32Min = 0x40, kCS64Max = 0x50,
    kCS64Min = 0x60, kCNegone = 0x70, kCOne = 0x80, kCGarbage1 = 0x90, kCGarbage2 = 0xA0,
};
struct CviConst {
    s32 idx;
    u32 w[4];
};
const CviConst kCvi[] = {
    {kCZero, {0, 0, 0, 0}},
    {kCS16Max, {0x7FFFu, 0, 0, 0}},
    {kCS16Min, {0xFFFF8000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
    {kCS32Max, {0x7FFFFFFFu, 0, 0, 0}},
    {kCS32Min, {0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
    {kCS64Max, {0xFFFFFFFFu, 0x7FFFFFFFu, 0, 0}},
    {kCS64Min, {0, 0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu}},
    {kCNegone, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}},
    {kCOne, {1u, 0, 0, 0}},
    {kCGarbage1, {0x1337u, 0x1338u, 0x1339u, 0x133Au}},
    {kCGarbage2, {0xDEADBEEFu, 0xDEADBEEEu, 0xDEADBEEDu, 0xDEADBEECu}},
};
void setup_vi_constants(u8* vu0_mem) {
    for (const CviConst& c : kCvi) std::memcpy(vu0_mem + c.idx * 4, c.w, 16);
}

// {op, line in integer.expected, kind, s, t, printed vi01, "(no flag changes)"}
const IRow kInteger[] = {
    {"viadd", 3, Kind::Reg, 0, 0, 0x0000u, true},
    {"viadd", 4, Kind::Reg, 0, 1, 0x0001u, true},
    {"viadd", 5, Kind::Reg, 1, 1, 0x0002u, true},
    {"viadd", 6, Kind::Reg, 1, 0, 0x0001u, true},
    {"viadd", 7, Kind::Reg, 2, 2, 0x0004u, true},
    {"viadd", 8, Kind::Reg, -1, 1, 0x0000u, true},
    {"viadd", 9, Kind::Reg, -1, -1, 0xfffeu, true},
    {"viadd", 10, Kind::Reg, 57005, 65535, 0xdeacu, true},
    {"viadd", 11, Kind::Reg, 57005, 3855, 0xedbcu, true},
    {"viadd", 12, Kind::Mem, kCZero, kCZero, 0x0000u, true},
    {"viadd", 13, Kind::Mem, kCZero, kCOne, 0x0001u, true},
    {"viadd", 14, Kind::Mem, kCOne, kCZero, 0x0001u, true},
    {"viadd", 15, Kind::Mem, kCOne, kCOne, 0x0002u, true},
    {"viadd", 16, Kind::Mem, kCOne, kCNegone, 0x0000u, true},
    {"viadd", 17, Kind::Mem, kCS16Max, kCS16Max, 0xfffeu, true},
    {"viadd", 18, Kind::Mem, kCS16Min, kCS16Min, 0x0000u, true},
    {"viadd", 19, Kind::Mem, kCS32Max, kCS32Max, 0xfffeu, true},
    {"viadd", 20, Kind::Mem, kCS32Min, kCS32Min, 0x0000u, true},
    {"viadd", 21, Kind::Mem, kCS64Max, kCS64Max, 0xfffeu, true},
    {"viadd", 22, Kind::Mem, kCS64Min, kCS64Min, 0x0000u, true},
    {"viadd", 23, Kind::Mem, kCGarbage1, kCGarbage2, 0xd226u, true},
    {"viadd", 24, Kind::Zero, 0, 0, 0x0000u, true},
    {"viaddi", 27, Kind::Reg, 0, 0, 0x0000u, true},
    {"viaddi", 28, Kind::Reg, 1, 1, 0x0002u, true},
    {"viaddi", 29, Kind::Reg, 0, 15, 0x000fu, true},
    {"viaddi", 30, Kind::Reg, 0, -16, 0xfff0u, true},
    {"viaddi", 31, Kind::Reg, 1233, 1, 0x04d2u, true},
    {"viaddi", 32, Kind::Mem, kCZero, 0, 0x0000u, true},
    {"viaddi", 33, Kind::Mem, kCZero, 1, 0x0001u, true},
    {"viaddi", 34, Kind::Mem, kCOne, 0, 0x0001u, true},
    {"viaddi", 35, Kind::Mem, kCOne, 1, 0x0002u, true},
    {"viaddi", 36, Kind::Mem, kCOne, -1, 0x0000u, true},
    {"viaddi", 37, Kind::Mem, kCS16Max, 15, 0x800eu, true},
    {"viaddi", 38, Kind::Mem, kCS16Min, -16, 0x7ff0u, true},
    {"viaddi", 39, Kind::Mem, kCS32Max, 15, 0x000eu, true},
    {"viaddi", 40, Kind::Mem, kCS32Min, -16, 0xfff0u, true},
    {"viaddi", 41, Kind::Mem, kCS64Max, 15, 0x000eu, true},
    {"viaddi", 42, Kind::Mem, kCS64Min, -15, 0xfff1u, true},
    {"viaddi", 43, Kind::Mem, kCGarbage1, 3, 0x133au, true},
    {"viaddi", 44, Kind::Zero, 0, 0, 0x0000u, true},
    {"viand", 47, Kind::Reg, 0, 0, 0x0000u, true},
    {"viand", 48, Kind::Reg, 0, 1, 0x0000u, true},
    {"viand", 49, Kind::Reg, 1, 1, 0x0001u, true},
    {"viand", 50, Kind::Reg, 1, 0, 0x0000u, true},
    {"viand", 51, Kind::Reg, 2, 2, 0x0002u, true},
    {"viand", 52, Kind::Reg, -1, 1, 0x0001u, true},
    {"viand", 53, Kind::Reg, -1, -1, 0xffffu, true},
    {"viand", 54, Kind::Reg, 57005, 65535, 0xdeadu, true},
    {"viand", 55, Kind::Reg, 57005, 3855, 0x0e0du, true},
    {"viand", 56, Kind::Mem, kCZero, kCZero, 0x0000u, true},
    {"viand", 57, Kind::Mem, kCZero, kCOne, 0x0000u, true},
    {"viand", 58, Kind::Mem, kCOne, kCZero, 0x0000u, true},
    {"viand", 59, Kind::Mem, kCOne, kCOne, 0x0001u, true},
    {"viand", 60, Kind::Mem, kCOne, kCNegone, 0x0001u, true},
    {"viand", 61, Kind::Mem, kCS16Max, kCS16Max, 0x7fffu, true},
    {"viand", 62, Kind::Mem, kCS16Min, kCS16Min, 0x8000u, true},
    {"viand", 63, Kind::Mem, kCS32Max, kCS32Max, 0xffffu, true},
    {"viand", 64, Kind::Mem, kCS32Min, kCS32Min, 0x0000u, true},
    {"viand", 65, Kind::Mem, kCS64Max, kCS64Max, 0xffffu, true},
    {"viand", 66, Kind::Mem, kCS64Min, kCS64Min, 0x0000u, true},
    {"viand", 67, Kind::Mem, kCGarbage1, kCGarbage2, 0x1227u, true},
    {"viand", 68, Kind::Zero, 0, 0, 0x0000u, true},
    {"vior", 71, Kind::Reg, 0, 0, 0x0000u, true},
    {"vior", 72, Kind::Reg, 0, 1, 0x0001u, true},
    {"vior", 73, Kind::Reg, 1, 1, 0x0001u, true},
    {"vior", 74, Kind::Reg, 1, 0, 0x0001u, true},
    {"vior", 75, Kind::Reg, 2, 2, 0x0002u, true},
    {"vior", 76, Kind::Reg, -1, 1, 0xffffu, true},
    {"vior", 77, Kind::Reg, -1, -1, 0xffffu, true},
    {"vior", 78, Kind::Reg, 57005, 65535, 0xffffu, true},
    {"vior", 79, Kind::Reg, 57005, 3855, 0xdfafu, true},
    {"vior", 80, Kind::Mem, kCZero, kCZero, 0x0000u, true},
    {"vior", 81, Kind::Mem, kCZero, kCOne, 0x0001u, true},
    {"vior", 82, Kind::Mem, kCOne, kCZero, 0x0001u, true},
    {"vior", 83, Kind::Mem, kCOne, kCOne, 0x0001u, true},
    {"vior", 84, Kind::Mem, kCOne, kCNegone, 0xffffu, true},
    {"vior", 85, Kind::Mem, kCS16Max, kCS16Max, 0x7fffu, true},
    {"vior", 86, Kind::Mem, kCS16Min, kCS16Min, 0x8000u, true},
    {"vior", 87, Kind::Mem, kCS32Max, kCS32Max, 0xffffu, true},
    {"vior", 88, Kind::Mem, kCS32Min, kCS32Min, 0x0000u, true},
    {"vior", 89, Kind::Mem, kCS64Max, kCS64Max, 0xffffu, true},
    {"vior", 90, Kind::Mem, kCS64Min, kCS64Min, 0x0000u, true},
    {"vior", 91, Kind::Mem, kCGarbage1, kCGarbage2, 0xbfffu, true},
    {"vior", 92, Kind::Zero, 0, 0, 0x0000u, true},
    {"visub", 95, Kind::Reg, 0, 0, 0x0000u, true},
    {"visub", 96, Kind::Reg, 0, 1, 0xffffu, true},
    {"visub", 97, Kind::Reg, 1, 1, 0x0000u, true},
    {"visub", 98, Kind::Reg, 1, 0, 0x0001u, true},
    {"visub", 99, Kind::Reg, 2, 2, 0x0000u, true},
    {"visub", 100, Kind::Reg, -1, 1, 0xfffeu, true},
    {"visub", 101, Kind::Reg, -1, -1, 0x0000u, true},
    {"visub", 102, Kind::Reg, 57005, 65535, 0xdeaeu, true},
    {"visub", 103, Kind::Reg, 57005, 3855, 0xcf9eu, true},
    {"visub", 104, Kind::Mem, kCZero, kCZero, 0x0000u, true},
    {"visub", 105, Kind::Mem, kCZero, kCOne, 0xffffu, true},
    {"visub", 106, Kind::Mem, kCOne, kCZero, 0x0001u, true},
    {"visub", 107, Kind::Mem, kCOne, kCOne, 0x0000u, true},
    {"visub", 108, Kind::Mem, kCOne, kCNegone, 0x0002u, true},
    {"visub", 109, Kind::Mem, kCS16Max, kCS16Max, 0x0000u, true},
    {"visub", 110, Kind::Mem, kCS16Min, kCS16Min, 0x0000u, true},
    {"visub", 111, Kind::Mem, kCS32Max, kCS32Max, 0x0000u, true},
    {"visub", 112, Kind::Mem, kCS32Min, kCS32Min, 0x0000u, true},
    {"visub", 113, Kind::Mem, kCS64Max, kCS64Max, 0x0000u, true},
    {"visub", 114, Kind::Mem, kCS64Min, kCS64Min, 0x0000u, true},
    {"visub", 115, Kind::Mem, kCGarbage1, kCGarbage2, 0x5448u, true},
    {"visub", 116, Kind::Zero, 0, 0, 0x0000u, true},
};

u32 int_fn(const std::string& op) {
    if (op == "viadd") return s1::VIADD;
    if (op == "visub") return s1::VISUB;
    if (op == "viand") return s1::VIAND;
    if (op == "vior") return s1::VIOR;
    return s1::VIADDI;
}
/// SET_VI: lui/ori $t4 then ctc2 $t4, reg.
void set_vi(std::vector<u32>& p, u32 reg, u32 v) {
    p.insert(p.end(), {LUI(12, v >> 16), ORI(12, 12, v & 0xFFFFu), XFER(c2::CTC2, 12, reg)});
}
/// SET_VI_M: vi = the constant's address / 16, then vilwr.lane vi, (vi).
void set_vi_m(std::vector<u32>& p, u32 reg, s32 idx, u32 lane_dest) {
    set_vi(p, reg, u32(idx) / 4u);
    p.push_back(S2(s2::VILWR, lane_dest, reg, reg));
    p.push_back(kVnop);
}

/// Replays one row the way integer.cpp does; returns vi01 and whether the flags changed.
u32 integer_via_interp(const IRow& r, bool& flags_same) {
    const std::string op = r.op;
    const bool imm = op == "viaddi";
    Cpu c;
    setup_vi_constants(c.ctx->vu0_mem);
    std::vector<u32> p = {XFER(c2::CTC2, 0, 16), XFER(c2::CTC2, 0, 17), XFER(c2::CTC2, 0, 18), kVnop,
                          XFER(c2::CFC2, 13, 16), XFER(c2::CFC2, 14, 17), XFER(c2::CFC2, 15, 18)};
    if (r.kind == Kind::Zero) {
        if (imm) {  // SET_VI_M(vi01, GARBAGE1, y); SET_VI_M(vi02, GARBAGE1, z); viaddi vi00, vi02, 4
            set_vi_m(p, 1, kCGarbage1, 4);
            set_vi_m(p, 2, kCGarbage1, 2);
            p.push_back(VIADDI(0, 2, 4));
        } else {
            set_vi(p, 1, 0x1337);
            set_vi(p, 2, 0xDEAD);
            set_vi(p, 3, 0x7331);
            p.push_back(VI(int_fn(op), 0, 2, 3));
        }
        p.push_back(VI(s1::VIOR, 1, 0, 0));
    } else {
        if (r.kind == Kind::Reg) {
            set_vi(p, 1, 0x1337);
            set_vi(p, 2, u32(r.s));
            if (!imm) set_vi(p, 3, u32(r.t));
        } else {
            set_vi_m(p, 1, kCGarbage1, 8);
            set_vi_m(p, 2, r.s, 8);
            if (!imm) set_vi_m(p, 3, r.t, 8);
        }
        p.push_back(imm ? VIADDI(1, 2, r.t) : VI(int_fn(op), 1, 2, 3));
    }
    p.insert(p.end(), {XFER(c2::CFC2, 2, 1), kVnop, XFER(c2::CFC2, 16, 16), XFER(c2::CFC2, 17, 17),
                       XFER(c2::CFC2, 18, 18)});
    c.run(p);
    flags_same = c.ctx->gpr[13].d[0] == c.ctx->gpr[16].d[0] && c.ctx->gpr[14].d[0] == c.ctx->gpr[17].d[0] &&
                 c.ctx->gpr[15].d[0] == c.ctx->gpr[18].d[0];
    return c.ctx->gpr[2].w[0];
}

/// The same row through the helpers alone (Zero rows: the vi00 write is dropped, vi01 = 0).
u32 integer_via_helpers(const IRow& r) {
    if (r.kind == Kind::Zero) return 0;
    u8 mem[4096] = {};
    setup_vi_constants(mem);
    u32 vi[32] = {};
    auto load = [&](u32 reg, s32 v) {
        if (r.kind == Kind::Reg) {
            ops::ctc2(vi, reg, u32(v));
        } else {
            ops::ctc2(vi, reg, u32(v) / 4u);
            vi[reg] = ops::vilwr(mem, vi[reg], 8);
        }
    };
    load(2, r.s);
    const std::string op = r.op;
    if (op == "viaddi") return ops::viaddi(vi[2], r.t);
    load(3, r.t);
    if (op == "viadd") return ops::viadd(vi[2], vi[3]);
    if (op == "visub") return ops::visub(vi[2], vi[3]);
    if (op == "viand") return ops::viand(vi[2], vi[3]);
    return ops::vior(vi[2], vi[3]);
}

// ---- the emitter harness: lift `words` (+ jr $ra; nop) and render it ----
Image make_image(u32 vaddr, const std::vector<u32>& words) {
    Image img;
    img.title = "vu0";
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
    const ir::IrFunction fn = lift_fn(0x00300000u, words, "vu0_fn");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    return emit::emit_function_text(fn);
}
bool has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }

}  // namespace

TEST_CASE("vu0: every integer.expected row is embedded") {
    CHECK(sizeof kInteger / sizeof kInteger[0] == 106);
}

TEST_CASE("vu0: integer.expected through the helpers and the interpreter") {
    std::size_t via_h = 0, n_h = 0, via_i = 0;
    const std::size_t n = sizeof kInteger / sizeof kInteger[0];
    for (const IRow& r : kInteger) {
        INFO("integer.expected:", r.line, " ", r.op);
        bool flags_same = false;
        const u32 got = integer_via_interp(r, flags_same);
        CHECK(got == r.want);
        CHECK(flags_same == r.noflags);
        if (got == r.want && flags_same == r.noflags) ++via_i;
        if (r.kind != Kind::Zero) {
            ++n_h;
            const u32 h = integer_via_helpers(r);
            CHECK(h == r.want);
            if (h == r.want) ++via_h;
        }
    }
    MESSAGE((std::string("integer.expected: ") + std::to_string(via_i) + "/" + std::to_string(n) + " rows match via the interpreter, " +
            std::to_string(via_h) + "/" + std::to_string(n_h) + " via the helpers (\"-> $0\" rows: interpreter only)"));
}

// ============================================================ transfer.expected (30 rows)

TEST_CASE("vu0: transfer.expected -- lqc2/sqc2, cfc2/ctc2, qmfc2/qmtc2, vf0 and $0 targets") {
    int match = 0;
    int total = 0;
    auto row = [&](const char* what, bool ok) {
        INFO("transfer.expected: ", what);
        CHECK(ok);
        ++total;
        if (ok) ++match;
    };
    const u32 pattern = 0x00200010u;  // &CF_PATTERN[1]
    const u128 cf0 = W(0x45678123u, 0x9ABCDEF0u, 0xDEADBEEFu, 0xC0DE1337u);
    const u128 cf1 = W(0x23456789u, 0xABCDEF01u, 0xBEEFDEADu, 0xC0DEC0DEu);
    const u128 cf2 = W(0x8899AABBu, 0xCCDDEEFFu, 0x00112233u, 0x44556677u);
    auto fill = [&](Ctx* ctx) {
        mem_write128(ctx, pattern - 16, cf0);
        mem_write128(ctx, pattern, cf1);
        mem_write128(ctx, pattern + 16, cf2);
    };
    auto splat = [](u32 v) { return W(v, v, v, v); };

    // lqc2 +0 / +16 / -16: qmtc2 of 0x01234567 x4 first, then lqc2 $vf1, off($4); qmfc2.
    for (const s32 off : {0, 16, -16}) {
        Cpu c;
        fill(c.ctx);
        c.ctx->gpr[4].d[0] = pattern;
        c.ctx->gpr[2] = splat(0x01234567u);
        c.run({XFER(c2::QMTC2, 2, 1), LQC2(1, 4, off), XFER(c2::QMFC2, 2, 1)});
        const u128& want = off == 0 ? cf1 : off == 16 ? cf2 : cf0;
        row("lqc2", same(c.ctx->gpr[2], want));
    }
    {  // "lqc2 -> $vf0: 3f800000 00000000 00000000 00000000"
        Cpu c;
        fill(c.ctx);
        c.ctx->gpr[4].d[0] = pattern - 16;
        c.run({LQC2(0, 4, 0), kVnop, XFER(c2::QMFC2, 2, 0)});
        row("lqc2 -> $vf0", same(c.ctx->gpr[2], W(0, 0, 0, 0x3f800000u)));
    }
    // sqc2 +0 / +16 / -16 of t x4 into WRITE_BUFFER[1] (+off): the stored quadword.
    const struct {
        u32 v;
        s32 off;
    } sq[] = {{0x01234567u, 0}, {0x89ABCDEFu, 16}, {0x76543210u, -16}};
    for (const auto& s : sq) {
        Cpu c;
        fill(c.ctx);
        c.ctx->gpr[4].d[0] = pattern;
        c.ctx->gpr[2] = splat(s.v);
        c.run({XFER(c2::QMTC2, 2, 1), SQC2(1, 4, s.off)});
        row("sqc2", same(mem_read128(c.ctx, pattern + u32(s.off)), splat(s.v)));
    }
    {  // "cfc2: 12345678 12345678 ffffffff ffffffff" (ctc2 ~0 -> vi21 (I) first)
        Cpu c;
        c.ctx->gpr[2] = splat(0x12345678u);
        c.run({ADDIU(8, 0, -1), kVnop, XFER(c2::CTC2, 8, 21), kVnop, XFER(c2::CFC2, 2, 21)});
        row("cfc2", same(c.ctx->gpr[2], W(0xffffffffu, 0xffffffffu, 0x12345678u, 0x12345678u)));
        c.run({kVnop, XFER(c2::CFC2, 0, 21)});  // "cfc2 -> $0: 00000000 ..."
        row("cfc2 -> $0", same(c.ctx->gpr[0], W(0, 0, 0, 0)));
    }
    {  // "TPC's value after executing VU subroutine: 0000001f": needs VU0 micro mode (M5).
        // Replayed as what M1 guarantees instead: vcallms stops the guest loudly (exit 253).
        Cpu c;
        mem_write32(c.ctx, kBase, kVcallms0);
        mem_write32(c.ctx, kBase + 4, kBreak);
        ps2::interp_run(c.ctx, 10);
        CHECK(c.ctx->exited);
        CHECK(c.ctx->exit_code == 253);
        CHECK(c.ctx->pc == kBase + 4);
        ++total;  // counted, not matched: out of scope until M5
    }
    // "ctc2 -> viNN: ..." in the driver's order, one register file carried through.
    const struct {
        u32 reg;
        u32 want;
    } ctc[] = {{0, 0x00000000u},  {1, 0x0000ffffu},  {16, 0x00000fc0u}, {17, 0x00000000u},
               {18, 0x00ffffffu}, {19, 0x00002e30u}, {20, 0x007fffffu}, {21, 0xffffffffu},
               {22, 0xffffffffu}, {23, 0x00000000u}, {24, 0x00000c0cu}, {25, 0x00000000u},
               {27, 0x0000ffffu}, {28, 0x00000000u}, {29, 0x00000000u}, {31, 0x0000ffffu}};
    {
        Cpu c;
        for (const auto& k : ctc) {
            c.run({ADDIU(8, 0, -1), kVnop, XFER(c2::CTC2, 8, k.reg), kVnop, XFER(c2::CFC2, 2, k.reg)});
            char what[32];
            std::snprintf(what, sizeof what, "ctc2 -> vi%02u", unsigned(k.reg));
            row(what, c.ctx->gpr[2].w[0] == k.want);
            // helper parity on the same register file
            CHECK(ops::cfc2(c.ctx->vi, k.reg) == k.want);
        }
    }
    {  // qmfc2 of vf0 / to $0; qmtc2 round trip; qmtc2 -> vf0
        Cpu c;
        c.ctx->gpr[2] = splat(0x12345678u);
        c.run({kVnop, XFER(c2::QMFC2, 2, 0)});
        row("qmfc2", same(c.ctx->gpr[2], W(0, 0, 0, 0x3f800000u)));
        c.run({kVnop, XFER(c2::QMFC2, 0, 0)});
        row("qmfc2 -> $0", same(c.ctx->gpr[0], W(0, 0, 0, 0)));
        c.ctx->gpr[2] = splat(0x12345678u);
        c.run({kVnop, XFER(c2::QMTC2, 2, 1), kVnop, XFER(c2::QMFC2, 2, 1)});
        row("qmtc2", same(c.ctx->gpr[2], splat(0x12345678u)));
        c.ctx->gpr[2] = splat(0x12345678u);
        c.run({kVnop, XFER(c2::QMTC2, 2, 0), kVnop, XFER(c2::QMFC2, 2, 0)});
        row("qmtc2 -> $vf0", same(c.ctx->gpr[2], W(0, 0, 0, 0x3f800000u)));
    }
    CHECK(total == 30);
    MESSAGE((std::string("transfer.expected: ") + std::to_string(match) + "/" + std::to_string(total) +
            " rows match via the interpreter (the TPC row needs VU0 micro mode, M5)"));
    CHECK(match == 29);
}

TEST_CASE("vu0: cfc2 sign-extends into the low doubleword; the .I interlock forms behave the same") {
    Cpu c;
    c.ctx->gpr[2] = W(0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u);
    c.ctx->gpr[3].d[0] = 0x80001234u;
    c.run({XFER(c2::CTC2, 3, 22, true), XFER(c2::CFC2, 2, 22, true), XFER(c2::QMTC2, 2, 5, true),
           XFER(c2::QMFC2, 4, 5, true)});
    CHECK(c.ctx->gpr[2].d[0] == 0xFFFFFFFF80001234ull);
    CHECK(c.ctx->gpr[2].d[1] == 0x4444444433333333ull);
    CHECK(same(c.ctx->vf[5], c.ctx->gpr[2]));
    CHECK(same(c.ctx->gpr[4], c.ctx->gpr[2]));
}

// ============================================== micro-mode recordings of the same operations

TEST_CASE("vu0: random.expected -- RINIT / RXOR / RNEXT / RGET (all 40 register lines)") {
    const u128 garbage = W(0x01234567u, 0x89ABCDEFu, 0xFEDCBA98u, 0x76543210u);
    const u128 zeroone = W(0x3F800000u, 0x3FFFFFFFu, 0x00000000u, 0xFFFFFFFFu);
    int match = 0;
    int total = 0;
    auto check4 = [&](const u128& v, u32 want) {
        const bool ok = same(v, W(want, want, want, want));
        CHECK_MESSAGE(ok, hex(v));
        ++total;
        if (ok) ++match;
    };
    {  // RINIT field; RGET.xyzw vf(1+field)
        const u32 want[] = {0x3fa34567u, 0x3fabcdefu, 0x3fdcba98u, 0x3fd43210u};
        Cpu c;
        c.ctx->vf[16] = garbage;
        std::vector<u32> p;
        for (u32 f = 0; f < 4; ++f) {
            p.push_back(S2(s2::VRINIT, f, 0, 16));
            p.push_back(S2(s2::VRGET, 0xF, 1 + f, 0));
        }
        c.run(p);
        for (u32 f = 0; f < 4; ++f) check4(c.ctx->vf[1 + f], want[f]);
    }
    {  // RINIT vf0.x; RXOR field; RGET
        const u32 want[] = {0x3fa34567u, 0x3f888888u, 0x3fd43210u, 0x3f800000u};
        Cpu c;
        c.ctx->vf[16] = garbage;
        std::vector<u32> p = {S2(s2::VRINIT, 0, 0, 0)};
        for (u32 f = 0; f < 4; ++f) {
            p.push_back(S2(s2::VRXOR, f, 0, 16));
            p.push_back(S2(s2::VRGET, 0xF, 1 + f, 0));
        }
        c.run(p);
        for (u32 f = 0; f < 4; ++f) check4(c.ctx->vf[1 + f], want[f]);
    }
    // RINIT field of s; four RNEXT.xyzw into vf1..vf4.
    const struct {
        const u128* s;
        u32 field;
        u32 want[4];
    } next[] = {
        {&zeroone, 0, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {&zeroone, 1, {0x3ffffffeu, 0x3ffffffcu, 0x3ffffff8u, 0x3ffffff0u}},
        {&zeroone, 2, {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u}},
        {&zeroone, 3, {0x3ffffffeu, 0x3ffffffcu, 0x3ffffff8u, 0x3ffffff0u}},
        {&garbage, 0, {0x3fc68aceu, 0x3f8d159du, 0x3f9a2b3bu, 0x3fb45677u}},
        {&garbage, 1, {0x3fd79bdeu, 0x3faf37bcu, 0x3fde6f79u, 0x3fbcdef2u}},
        {&garbage, 2, {0x3fb97530u, 0x3ff2ea61u, 0x3fe5d4c3u, 0x3fcba987u}},
        {&garbage, 3, {0x3fa86420u, 0x3fd0c840u, 0x3fa19081u, 0x3fc32102u}},
    };
    for (const auto& n : next) {
        INFO("RNEXT field ", n.field);
        Cpu c;
        c.ctx->vf[16] = *n.s;
        c.run({S2(s2::VRINIT, n.field, 0, 16), S2(s2::VRNEXT, 0xF, 1, 0), S2(s2::VRNEXT, 0xF, 2, 0),
               S2(s2::VRNEXT, 0xF, 3, 0), S2(s2::VRNEXT, 0xF, 4, 0)});
        u32 r = ops::vrinit(n.s->w[n.field]);
        for (u32 k = 0; k < 4; ++k) {
            check4(c.ctx->vf[1 + k], n.want[k]);
            r = ops::vrnext(r);
            CHECK((ops::kVuOne | r) == n.want[k]);  // helper parity
        }
    }
    CHECK(total == 40);
    MESSAGE((std::string("random.expected: ") + std::to_string(match) + "/" + std::to_string(total) + " register lines match"));
}

TEST_CASE("vu0: clip.expected basic rows -- vclipw.xyz fs, ft.w") {
    const u128 fullpos = W(0x40000000u, 0x40000000u, 0x40000000u, 0x40000000u);
    const u128 fullneg = W(0xC0000000u, 0xC0000000u, 0xC0000000u, 0xC0000000u);
    const u128 halfpos = W(0x40000000u, 0xC0000000u, 0x40000000u, 0xC0000000u);
    const u128 halfneg = W(0xC0000000u, 0x40000000u, 0xC0000000u, 0x40000000u);
    const u128 wzero = W(0, 0, 0, 0);
    const u128 wnegzero = W(0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u);
    const u128 wnegone = W(0xBF800000u, 0xBF800000u, 0xBF800000u, 0xBF800000u);
    const u128 vmax = W(0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu);
    const u128 vmin = W(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    const struct {
        const char* name;
        const u128* s;
        const u128* t;
        u32 want;
    } rows[] = {
        {"FULL POS x -1", &fullpos, &wnegone, 0x0015u}, {"FULL NEG x -1", &fullneg, &wnegone, 0x002au},
        {"HALF POS x -1", &halfpos, &wnegone, 0x0019u}, {"HALF NEG x -1", &halfneg, &wnegone, 0x0026u},
        {"HALF NEG x  0", &halfneg, &wzero, 0x0026u},   {"HALF NEG x -0", &halfneg, &wnegzero, 0x0026u},
        {" 0 x -0", &wzero, &wnegzero, 0x0000u},        {"-0 x  0", &wnegzero, &wzero, 0x0000u},
        {"FULL POS x FULL POS", &fullpos, &fullpos, 0x0000u}, {"HALF NEG x HALF NEG", &halfneg, &halfneg, 0x0000u},
        {"MIN x 0", &vmin, &wzero, 0x002au},            {"MAX x 0", &vmax, &wzero, 0x0015u},
        {"0 x MIN", &wzero, &vmin, 0x0000u},            {"0 x MAX", &wzero, &vmax, 0x0000u},
    };
    int match = 0;
    for (const auto& r : rows) {
        INFO("clip.expected: ", r.name);
        Cpu c;
        c.ctx->vf[1] = *r.s;
        c.ctx->vf[2] = *r.t;
        c.run({XFER(c2::CTC2, 0, 18), S2(s2::VCLIP, 0xE, 2, 1), XFER(c2::CFC2, 3, 18)});
        const u32 fcget = c.ctx->gpr[3].w[0] & 0xFFFu;  // FCGET: the low 12 bits
        CHECK(fcget == r.want);
        CHECK((ops::vclip(0, *r.s, r.t->w[3]) & 0xFFFu) == r.want);
        if (fcget == r.want) ++match;
    }
    MESSAGE((std::string("clip.expected: ") + std::to_string(match) + "/14 basic rows match (Multi rows: micro-mode timing)"));
    // The register shifts: two clips keep both results, 24 bits wide.
    CHECK(ops::vclip(ops::vclip(0, fullpos, wnegone.w[3]), fullneg, wnegone.w[3]) == 0x56Au);
    CHECK(ops::vclip(0xFFFFFFu, wzero, wzero.w[3]) == 0xFFFFC0u);
}

TEST_CASE("vu0: fdivdelay.expected settled results -- DIV/RSQRT of vf0.w by 4.0 and 16.0, read via MULq") {
    // I = 4.0 or 16.0; vmuli.w vf16, vf0 (vf16.w = 1.0 * I); vdiv/vrsqrt Q, vf0w, vf16w;
    // vmulq.xyzw vf1, vf0 -> (0, 0, 0, Q).
    const struct {
        const char* what;
        u32 i;
        bool rsqrt;
        u32 q;
    } rows[] = {{"DIV 4", 0x40800000u, false, 0x3e800000u},
                {"DIV 16", 0x41800000u, false, 0x3d800000u},
                {"RSQRT 4", 0x40800000u, true, 0x3f000000u},
                {"RSQRT 16", 0x41800000u, true, 0x3e800000u}};
    for (const auto& r : rows) {
        INFO(r.what);
        Cpu c;
        c.ctx->gpr[2].d[0] = r.i;
        c.run({XFER(c2::CTC2, 2, 21), S1(s1::VMULi, 1, 0, 0, 16), FDIV(r.rsqrt ? s2::VRSQRT : s2::VDIV, 0, 3, 16, 3),
               S2(s2::VWAITQ, 0, 0, 0), S1(s1::VMULq, 0xF, 0, 0, 1)});
        CHECK(same(c.ctx->vf[1], W(0, 0, 0, r.q)));
        CHECK(c.ctx->vi[ops::kViQ] == r.q);
    }
}

// ================================================================ interpreter vs helpers

TEST_CASE("vu0: every COP2 macro op: the interpreter does exactly what the helpers say") {
    struct St {
        u128 vf[32];
        u128 acc;
        u32 vi[32];
        u8 mem[4096];
    };
    auto init = [](St& s) {
        std::memset(&s, 0, sizeof s);
        s.vf[1] = W(0x12345678u, 0x9ABCDEF0u, 0x0F0F0F0Fu, 0xF0F0F0F0u);
        s.vf[2] = W(0x3FC00000u, 0xC0000000u, 0x40400000u, 0x3F000000u);  // 1.5, -2, 3, 0.5
        s.vf[3] = W(0x40000000u, 0x3E800000u, 0xBF800000u, 0x40800000u);  // 2, 0.25, -1, 4
        s.vf[4] = W(0x7F7FFFFFu, 0x00000005u, 0xFFFFFFF0u, 0x80000000u);
        s.acc = W(0x3F800000u, 0x3F800000u, 0xC0A00000u, 0x3F800000u);
        s.vi[2] = 5;
        s.vi[3] = 0x10;
        s.vi[ops::kViStatus] = 0x0C0u;
        s.vi[ops::kViClip] = 0x3u;
        s.vi[ops::kViR] = 0x234567u;
        s.vi[ops::kViI] = 0x40400000u;  // 3.0
        s.vi[ops::kViQ] = 0x3F000000u;  // 0.5
        for (int k = 0; k < 4096; ++k) s.mem[k] = u8(k * 7 + 1);
    };
    const u128 kV0 = ops::kVf0;
    struct Case {
        const char* name;
        u32 word;
        std::function<void(St&)> expect;
    };
    const u32 F = 0xF;
    const std::vector<Case> cases = {
        {"vadd", S1(s1::VADD, F, 3, 2, 1), [&](St& s) { s.vf[1] = ops::vadd(s.vf[1], s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vsubz.xz", S1(s1::VSUBbc | 2, 0xA, 3, 2, 1),
         [&](St& s) { s.vf[1] = ops::vsub(s.vf[1], s.vf[2], ops::vbc(s.vf[3], 2), 0xA, s.vi[17], s.vi[16]); }},
        {"vmulq", S1(s1::VMULq, F, 0, 2, 1),
         [&](St& s) { s.vf[1] = ops::vmul(s.vf[1], s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vmuli.y", S1(s1::VMULi, 4, 0, 2, 1),
         [&](St& s) { s.vf[1] = ops::vmul(s.vf[1], s.vf[2], ops::vsplat(s.vi[21]), 4, s.vi[17], s.vi[16]); }},
        {"vaddq", S1(s1::VADDq, F, 0, 2, 1),
         [&](St& s) { s.vf[1] = ops::vadd(s.vf[1], s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vsubi", S1(s1::VSUBi, F, 0, 2, 1),
         [&](St& s) { s.vf[1] = ops::vsub(s.vf[1], s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vmadd", S1(s1::VMADD, F, 3, 2, 1),
         [&](St& s) { s.vf[1] = ops::vmadd(s.vf[1], s.acc, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vmsubw", S1(s1::VMSUBbc | 3, F, 3, 2, 1),
         [&](St& s) { s.vf[1] = ops::vmsub(s.vf[1], s.acc, s.vf[2], ops::vbc(s.vf[3], 3), F, s.vi[17], s.vi[16]); }},
        {"vmaddi", S1(s1::VMADDi, F, 0, 2, 1),
         [&](St& s) { s.vf[1] = ops::vmadd(s.vf[1], s.acc, s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vmsubq", S1(s1::VMSUBq, F, 0, 2, 1),
         [&](St& s) { s.vf[1] = ops::vmsub(s.vf[1], s.acc, s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vmaxi", S1(s1::VMAXi, F, 0, 2, 1), [&](St& s) { s.vf[1] = ops::vmax(s.vf[1], s.vf[2], ops::vsplat(s.vi[21]), F); }},
        {"vminix", S1(s1::VMINIbc, F, 3, 2, 1), [&](St& s) { s.vf[1] = ops::vmini(s.vf[1], s.vf[2], ops::vbc(s.vf[3], 0), F); }},
        {"vmax", S1(s1::VMAX, F, 3, 2, 1), [&](St& s) { s.vf[1] = ops::vmax(s.vf[1], s.vf[2], s.vf[3], F); }},
        {"vmini.w", S1(s1::VMINI, 1, 3, 2, 1), [&](St& s) { s.vf[1] = ops::vmini(s.vf[1], s.vf[2], s.vf[3], 1); }},
        {"vopmsub", S1(s1::VOPMSUB, 0xE, 3, 2, 1),
         [&](St& s) { s.vf[1] = ops::vopmsub(s.vf[1], s.acc, s.vf[2], s.vf[3], 0xE, s.vi[17], s.vi[16]); }},
        {"vadda", S2(s2::VADDA, F, 3, 2), [&](St& s) { s.acc = ops::vadd(s.acc, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vsubay", S2(s2::VSUBAbc | 1, F, 3, 2),
         [&](St& s) { s.acc = ops::vsub(s.acc, s.vf[2], ops::vbc(s.vf[3], 1), F, s.vi[17], s.vi[16]); }},
        {"vmulax", S2(s2::VMULAbc, F, 3, 2),
         [&](St& s) { s.acc = ops::vmul(s.acc, s.vf[2], ops::vbc(s.vf[3], 0), F, s.vi[17], s.vi[16]); }},
        {"vmaddaz", S2(s2::VMADDAbc | 2, F, 3, 2),
         [&](St& s) { s.acc = ops::vmadd(s.acc, s.acc, s.vf[2], ops::vbc(s.vf[3], 2), F, s.vi[17], s.vi[16]); }},
        {"vmsubaw", S2(s2::VMSUBAbc | 3, F, 3, 2),
         [&](St& s) { s.acc = ops::vmsub(s.acc, s.acc, s.vf[2], ops::vbc(s.vf[3], 3), F, s.vi[17], s.vi[16]); }},
        {"vmulaq", S2(s2::VMULAq, F, 0, 2),
         [&](St& s) { s.acc = ops::vmul(s.acc, s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vmulai", S2(s2::VMULAi, F, 0, 2),
         [&](St& s) { s.acc = ops::vmul(s.acc, s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vaddaq", S2(s2::VADDAq, F, 0, 2),
         [&](St& s) { s.acc = ops::vadd(s.acc, s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vmaddaq", S2(s2::VMADDAq, F, 0, 2),
         [&](St& s) { s.acc = ops::vmadd(s.acc, s.acc, s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vaddai", S2(s2::VADDAi, F, 0, 2),
         [&](St& s) { s.acc = ops::vadd(s.acc, s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vmaddai", S2(s2::VMADDAi, F, 0, 2),
         [&](St& s) { s.acc = ops::vmadd(s.acc, s.acc, s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vsubaq", S2(s2::VSUBAq, F, 0, 2),
         [&](St& s) { s.acc = ops::vsub(s.acc, s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vmsubaq", S2(s2::VMSUBAq, F, 0, 2),
         [&](St& s) { s.acc = ops::vmsub(s.acc, s.acc, s.vf[2], ops::vsplat(s.vi[22]), F, s.vi[17], s.vi[16]); }},
        {"vsubai", S2(s2::VSUBAi, F, 0, 2),
         [&](St& s) { s.acc = ops::vsub(s.acc, s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vmsubai", S2(s2::VMSUBAi, F, 0, 2),
         [&](St& s) { s.acc = ops::vmsub(s.acc, s.acc, s.vf[2], ops::vsplat(s.vi[21]), F, s.vi[17], s.vi[16]); }},
        {"vmadda", S2(s2::VMADDA, F, 3, 2),
         [&](St& s) { s.acc = ops::vmadd(s.acc, s.acc, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vmula", S2(s2::VMULA, F, 3, 2), [&](St& s) { s.acc = ops::vmul(s.acc, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vsuba", S2(s2::VSUBA, F, 3, 2), [&](St& s) { s.acc = ops::vsub(s.acc, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vmsuba", S2(s2::VMSUBA, F, 3, 2),
         [&](St& s) { s.acc = ops::vmsub(s.acc, s.acc, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"vopmula", S2(s2::VOPMULA, 0xE, 3, 2), [&](St& s) { s.acc = ops::vopmula(s.acc, s.vf[2], s.vf[3], 0xE, s.vi[17], s.vi[16]); }},
        {"vitof12", S2(s2::VITOF12, F, 3, 4), [&](St& s) { s.vf[3] = ops::vitof(s.vf[3], s.vf[4], F, 12); }},
        {"vitof0.x", S2(s2::VITOF0, 8, 3, 4), [&](St& s) { s.vf[3] = ops::vitof(s.vf[3], s.vf[4], 8, 0); }},
        {"vftoi4", S2(s2::VFTOI4, F, 3, 2), [&](St& s) { s.vf[3] = ops::vftoi(s.vf[3], s.vf[2], F, 4); }},
        {"vftoi15", S2(s2::VFTOI15, F, 3, 4), [&](St& s) { s.vf[3] = ops::vftoi(s.vf[3], s.vf[4], F, 15); }},
        {"vabs", S2(s2::VABS, F, 3, 2), [&](St& s) { s.vf[3] = ops::vabs(s.vf[3], s.vf[2], F); }},
        {"vmove.xz", S2(s2::VMOVE, 0xA, 3, 2), [&](St& s) { s.vf[3] = ops::vmerge(s.vf[3], s.vf[2], 0xA); }},
        {"vmr32", S2(s2::VMR32, F, 3, 2), [&](St& s) { s.vf[3] = ops::vmr32(s.vf[3], s.vf[2], F); }},
        {"vmove from vf0", S2(s2::VMOVE, F, 3, 0), [&](St& s) { s.vf[3] = kV0; }},
        {"vclip", S2(s2::VCLIP, 0xE, 3, 2), [&](St& s) { s.vi[18] = ops::vclip(s.vi[18], s.vf[2], s.vf[3].w[3]); }},
        {"vnop", kVnop, [&](St&) {}},
        {"vwaitq", S2(s2::VWAITQ, 0, 0, 0), [&](St&) {}},
        {"vlqi", S2(s2::VLQI, F, 1, 2),
         [&](St& s) {
             s.vf[1] = ops::vu0_load(s.mem, 5);
             s.vi[2] = 6;
         }},
        {"vlqd.y", S2(s2::VLQD, 4, 1, 2),
         [&](St& s) {
             s.vi[2] = 4;
             s.vf[1] = ops::vmerge(s.vf[1], ops::vu0_load(s.mem, 4), 4);
         }},
        {"vsqi.xw", S2(s2::VSQI, 9, 3, 2),
         [&](St& s) {
             ops::vu0_store(s.mem, 0x10, s.vf[2], 9);
             s.vi[3] = 0x11;
         }},
        {"vsqd", S2(s2::VSQD, F, 3, 2),
         [&](St& s) {
             s.vi[3] = 0xF;
             ops::vu0_store(s.mem, 0xF, s.vf[2], F);
         }},
        {"vlqi via vi0 (no increment)", S2(s2::VLQI, F, 1, 0), [&](St& s) { s.vf[1] = ops::vu0_load(s.mem, 0); }},
        {"vilwr.z", S2(s2::VILWR, 2, 3, 2), [&](St& s) { s.vi[3] = ops::vilwr(s.mem, 5, 2); }},
        {"viswr.y", S2(s2::VISWR, 4, 3, 2), [&](St& s) { ops::viswr(s.mem, 5, 0x10, 4); }},
        {"vdiv", FDIV(s2::VDIV, 2, 1, 3, 2), [&](St& s) { s.vi[22] = ops::vdiv(s.vf[2].w[1], s.vf[3].w[2], s.vi[16]); }},
        {"vdiv by vf0.x", FDIV(s2::VDIV, 2, 0, 0, 0), [&](St& s) { s.vi[22] = ops::vdiv(s.vf[2].w[0], 0, s.vi[16]); }},
        {"vsqrt", FDIV(s2::VSQRT, 0, 0, 3, 2), [&](St& s) { s.vi[22] = ops::vsqrt(s.vf[3].w[2], s.vi[16]); }},
        {"vrsqrt", FDIV(s2::VRSQRT, 2, 3, 3, 3), [&](St& s) { s.vi[22] = ops::vrsqrt(s.vf[2].w[3], s.vf[3].w[3], s.vi[16]); }},
        {"vmtir", S2(s2::VMTIR, 2, 3, 4), [&](St& s) { s.vi[3] = ops::vmtir(s.vf[4].w[2]); }},
        {"vmfir", S2(s2::VMFIR, 0xD, 3, 3), [&](St& s) { s.vf[3] = ops::vmfir(s.vf[3], 0x10, 0xD); }},
        {"vrnext", S2(s2::VRNEXT, F, 3, 0),
         [&](St& s) {
             s.vi[20] = ops::vrnext(s.vi[20]);
             s.vf[3] = ops::vrget(s.vf[3], s.vi[20], F);
         }},
        {"vrget.x", S2(s2::VRGET, 8, 3, 0), [&](St& s) { s.vf[3] = ops::vrget(s.vf[3], s.vi[20], 8); }},
        {"vrinit", S2(s2::VRINIT, 3, 0, 4), [&](St& s) { s.vi[20] = ops::vrinit(s.vf[4].w[3]); }},
        {"vrxor", S2(s2::VRXOR, 1, 0, 2), [&](St& s) { s.vi[20] = ops::vrxor(s.vi[20], s.vf[2].w[1]); }},
        {"viadd", VI(s1::VIADD, 1, 2, 3), [&](St& s) { s.vi[1] = ops::viadd(5, 0x10); }},
        {"visub", VI(s1::VISUB, 1, 2, 3), [&](St& s) { s.vi[1] = ops::visub(5, 0x10); }},
        {"viand", VI(s1::VIAND, 1, 2, 3), [&](St& s) { s.vi[1] = ops::viand(5, 0x10); }},
        {"vior", VI(s1::VIOR, 1, 2, 3), [&](St& s) { s.vi[1] = ops::vior(5, 0x10); }},
        {"viaddi", VIADDI(1, 2, -7), [&](St& s) { s.vi[1] = ops::viaddi(5, -7); }},
        {"viadd to vi0", VI(s1::VIADD, 0, 2, 3), [&](St&) {}},
        {"vadd to vf0 (flags only)", S1(s1::VADD, F, 3, 2, 0),
         [&](St& s) { (void)ops::vadd(kV0, s.vf[2], s.vf[3], F, s.vi[17], s.vi[16]); }},
        {"qmfc2", XFER(c2::QMFC2, 5, 2), [&](St&) {}},
        {"qmtc2", XFER(c2::QMTC2, 5, 6), [&](St& s) { s.vf[6] = W(0xAAAA0001u, 0xAAAA0002u, 0xAAAA0003u, 0xAAAA0004u); }},
        {"ctc2 I", XFER(c2::CTC2, 5, 21), [&](St& s) { ops::ctc2(s.vi, 21, 0xAAAA0001u); }},
        {"ctc2 status", XFER(c2::CTC2, 5, 16), [&](St& s) { ops::ctc2(s.vi, 16, 0xAAAA0001u); }},
    };
    for (const Case& k : cases) {
        INFO("op: ", k.name);
        St want;
        init(want);
        k.expect(want);
        Cpu c;
        St start;
        init(start);
        for (int r = 1; r < 32; ++r) c.ctx->vf[r] = start.vf[r];
        c.ctx->vacc = start.acc;
        std::memcpy(c.ctx->vi, start.vi, sizeof start.vi);
        std::memcpy(c.ctx->vu0_mem, start.mem, sizeof start.mem);
        c.ctx->gpr[5] = W(0xAAAA0001u, 0xAAAA0002u, 0xAAAA0003u, 0xAAAA0004u);
        c.run({k.word});
        for (int r = 1; r < 32; ++r) {
            INFO("vf", r);
            CHECK_MESSAGE(same(c.ctx->vf[r], want.vf[r]), (hex(c.ctx->vf[r]) + " want " + hex(want.vf[r])));
        }
        CHECK(same(c.ctx->vacc, want.acc));
        for (int r = 0; r < 32; ++r) {
            INFO("vi", r);
            CHECK(c.ctx->vi[r] == want.vi[r]);
        }
        CHECK(std::memcmp(c.ctx->vu0_mem, want.mem, sizeof want.mem) == 0);
        if (std::string(k.name) == "qmfc2") CHECK(same(c.ctx->gpr[5], start.vf[2]));
    }
}

// ======================================================== hand-derived (UNVERIFIED) policy

TEST_CASE("vu0: FMAC results, MAC and status (UNVERIFIED policy pinned: ps2float + ps2tek flag layout)") {
    const u128 a = W(0x3FC00000u, 0xC0000000u, 0x40400000u, 0x3F000000u);  // 1.5, -2, 3, 0.5
    const u128 b = W(0x40000000u, 0x3E800000u, 0xBF800000u, 0x40800000u);  // 2, 0.25, -1, 4
    u32 mac = 0xFFFF, st = 0;
    const u128 r = ops::vadd(W(1, 2, 3, 4), a, b, 0xF, mac, st);
    CHECK(same(r, W(0x40600000u, 0xBFE00000u, 0x40000000u, 0x40900000u)));  // 3.5, -1.75, 2, 4.5
    CHECK(mac == 0x0040u);  // Sy
    CHECK(st == 0x082u);    // S | SS
    // x only, x - x = +0: Zx; the unselected fields keep their bits and get no flags.
    const u128 z = ops::vsub(W(1, 2, 3, 4), a, a, 0x8, mac, st);
    CHECK(same(z, W(0, 2, 3, 4)));
    CHECK(mac == 0x0008u);
    CHECK(st == (0x001u | 0x040u | 0x080u));  // Z | ZS, SS still sticky
    // overflow on w: MAX * MAX clamps, Ow + Sw? (positive: no S)
    const u128 o = ops::vmul(W(0, 0, 0, 0), W(0, 0, 0, 0x7F7FFFFFu), W(0, 0, 0, 0x7F7FFFFFu), 0x1, mac, st);
    CHECK(o.w[3] == 0x7FFFFFFFu);
    CHECK(mac == 0x1000u);
    CHECK((st & 0x0Fu) == 0x8u);
    CHECK((st & 0x200u) != 0);  // OS
    // underflow: U and Z together, as ps2float flushes.
    (void)ops::vmul(W(0, 0, 0, 0), W(0x00800000u, 0, 0, 0), W(0x00800000u, 0, 0, 0), 0x8, mac, st);
    CHECK(mac == (0x0800u | 0x0008u));
    // FDIV: 1/0 -> +MAX with D|DS; 0/0 -> I|IS; sqrt(-4) = 2 with I; sqrt clears D.
    u32 s2_ = 0;
    CHECK(ops::vdiv(0x3F800000u, 0, s2_) == 0x7FFFFFFFu);
    CHECK(s2_ == (0x020u | 0x800u));
    CHECK(ops::vdiv(0, 0x80000000u, s2_) == 0xFFFFFFFFu);
    CHECK(s2_ == (0x010u | 0x400u | 0x800u));
    CHECK(ops::vsqrt(0xC0800000u, s2_) == 0x40000000u);
    CHECK(s2_ == (0x010u | 0x400u | 0x800u));
    CHECK(ops::vsqrt(0x40800000u, s2_) == 0x40000000u);
    CHECK(s2_ == (0x400u | 0x800u));
    // FTOI/ITOF, ABS, MR32, OPMULA rotation.
    CHECK(ops::vftoi(W(0, 0, 0, 0), W(0x3FC00000u, 0xCF800000u, 0x4F800000u, 0xBF000000u), 0xF, 0).w[0] == 1u);
    CHECK(ops::vftoi(W(0, 0, 0, 0), W(0x3FC00000u, 0xCF800000u, 0x4F800000u, 0xBF000000u), 0xF, 4).w[0] == 24u);
    CHECK(ops::vftoi(W(0, 0, 0, 0), W(0, 0xCF800000u, 0x4F800000u, 0), 0xF, 0).w[1] == 0x80000000u);
    CHECK(ops::vftoi(W(0, 0, 0, 0), W(0, 0xCF800000u, 0x4F800000u, 0), 0xF, 0).w[2] == 0x7FFFFFFFu);
    CHECK(ops::vitof(W(0, 0, 0, 0), W(16, 0xFFFFFFF0u, 0, 1), 0xF, 4).w[0] == 0x3F800000u);
    CHECK(ops::vitof(W(0, 0, 0, 0), W(16, 0xFFFFFFF0u, 0, 1), 0xF, 4).w[1] == 0xBF800000u);
    CHECK(same(ops::vabs(W(9, 9, 9, 9), W(0x80000001u, 0xBF800000u, 0, 0xFFFFFFFFu), 0xE), W(1, 0x3F800000u, 0, 9)));
    CHECK(same(ops::vmr32(W(9, 9, 9, 9), W(1, 2, 3, 4), 0xF), W(2, 3, 4, 1)));
    const u128 xa = W(0x40000000u, 0x40400000u, 0x40800000u, 0);  // 2, 3, 4
    const u128 xb = W(0x40A00000u, 0x40C00000u, 0x40E00000u, 0);  // 5, 6, 7
    const u128 cross = ops::vopmula(W(0, 0, 0, 0x1234u), xa, xb, 0xF, mac, st);
    CHECK(cross.w[0] == 0x41A80000u);  // 3 * 7 = 21
    CHECK(cross.w[1] == 0x41A00000u);  // 4 * 5 = 20
    CHECK(cross.w[2] == 0x41400000u);  // 2 * 6 = 12
    CHECK(cross.w[3] == 0x1234u);      // w never computed
    // VMFIR sign-extends; VISWR zero-extends; VILWR picks the first selected field.
    CHECK(same(ops::vmfir(W(0, 0, 0, 0), 0x8001u, 0xF), W(0xFFFF8001u, 0xFFFF8001u, 0xFFFF8001u, 0xFFFF8001u)));
    u8 mem[4096] = {};
    ops::viswr(mem, 0x100 + 3, 0x8001u, 0x6);  // wraps: (0x103 * 16) & 0xFFF = 0x30
    CHECK(ops::vu0_load(mem, 3).w[1] == 0x8001u);
    CHECK(ops::vilwr(mem, 3, 0x6) == 0x8001u);
    CHECK(ops::vilwr(mem, 3, 0x1) == 0u);
    // CTC2 status keeps the current flags and replaces the sticky ones.
    u32 vi[32] = {};
    vi[16] = 0x0FFFu;
    ops::ctc2(vi, 16, 0);
    CHECK(ops::cfc2(vi, 16) == 0x03Fu);
    ops::ctc2(vi, 17, 0xFFFFu);  // MAC read-only
    CHECK(ops::cfc2(vi, 17) == 0u);
}

TEST_CASE("vu0: bc2f/bc2fl always taken, bc2t/bc2tl never (VU0 never busy at M1), no link") {
    const struct {
        u32 cond;
        const char* want;
    } rows[] = {{c2::BC2F, "followed, ran delay slot"},
                {c2::BC2FL, "followed, ran delay slot"},
                {c2::BC2T, "skipped, ran delay slot"},
                {c2::BC2TL, "skipped, skipped delay slot"}};
    for (const auto& r : rows) {
        INFO("bc2 cond ", r.cond);
        Cpu c;
        c.ctx->gpr[31].d[0] = 0x00ABCDEFu;
        c.run({LUI(2, 0), BC2(r.cond, 3), ORI(2, 2, 4), BEQ(0, 0, 2), kNop, ORI(2, 2, 1)});
        const u32 res = c.ctx->gpr[2].w[0];
        const std::string got = std::string((res & 1u) ? "followed" : "skipped") + ", " +
                                ((res & 4u) ? "ran delay slot" : "skipped delay slot");
        CHECK(got == r.want);
        CHECK(c.ctx->gpr[31].d[0] == 0x00ABCDEFu);
    }
    CHECK(!ops::vu0_busy(0));
    CHECK(ops::vu0_busy(1));
}

TEST_CASE("vu0: vcallms/vcallmsr stop the guest loudly (VU0 micro mode is M5); ctc2 CMSAR1 is stored") {
    for (const u32 w : {kVcallms0, S1(s1::VCALLMSR, 0, 0, 27, 0)}) {
        Cpu c;
        mem_write32(c.ctx, kBase, w);
        mem_write32(c.ctx, kBase + 4, kBreak);
        ps2::interp_run(c.ctx, 10);
        CHECK(c.ctx->exited);
        CHECK(c.ctx->exit_code == 253);
    }
    Cpu c;
    c.ctx->gpr[2].d[0] = 0x12345u;
    c.run({XFER(c2::CTC2, 2, 31), XFER(c2::CFC2, 3, 31), XFER(c2::CTC2, 2, 28), XFER(c2::CFC2, 4, 28)});
    CHECK(c.ctx->gpr[3].d[0] == 0x2345u);
    CHECK(c.ctx->gpr[4].d[0] == 0u);
}

// ============================================================================== emitter parity

TEST_CASE("vu0: COP2 macro ops lift as plain instructions; VCALLMS ends the block") {
    const ir::IrFunction fn = lift_fn(0x00300000u, {S1(s1::VADD, 0xF, 3, 2, 1), XFER(c2::QMFC2, 2, 1)}, "vu0_plain");
    REQUIRE(fn.liftable);
    REQUIRE(fn.blocks.size() == 1);
    CHECK(fn.blocks[0].term == ir::Term::Return);
    const ir::IrFunction ms = lift_fn(0x00300000u, {kNop, kVcallms0}, "vu0_callms");
    REQUIRE(ms.liftable);
    CHECK(ms.blocks[0].term == ir::Term::Unimplemented);
    CHECK(ms.blocks[0].target == 0x00300004u);
}

TEST_CASE("vu0: the emitter calls the interpreter's helper with the same operands, in order") {
    struct E {
        u32 word;
        const char* want;
    };
    const E rows[] = {
        {S1(s1::VADD, 0xF, 3, 2, 1), "ctx->vf[1] = ops::vadd(ctx->vf[1], ctx->vf[2], ctx->vf[3], 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VADDbc | 2, 0x8, 3, 2, 1),
         "ctx->vf[1] = ops::vadd(ctx->vf[1], ctx->vf[2], ops::vbc(ctx->vf[3], 2u), 8u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VSUB, 0xF, 3, 2, 1), "ctx->vf[1] = ops::vsub(ctx->vf[1], ctx->vf[2], ctx->vf[3], 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMUL, 0xF, 3, 2, 1), "ctx->vf[1] = ops::vmul(ctx->vf[1], ctx->vf[2], ctx->vf[3], 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMULq, 0xF, 0, 2, 1),
         "ctx->vf[1] = ops::vmul(ctx->vf[1], ctx->vf[2], ops::vsplat(ctx->vi[22]), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMULi, 0xF, 0, 2, 1),
         "ctx->vf[1] = ops::vmul(ctx->vf[1], ctx->vf[2], ops::vsplat(ctx->vi[21]), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMADD, 0xF, 3, 2, 1),
         "ctx->vf[1] = ops::vmadd(ctx->vf[1], ctx->vacc, ctx->vf[2], ctx->vf[3], 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMSUBbc | 3, 0xF, 3, 2, 1),
         "ctx->vf[1] = ops::vmsub(ctx->vf[1], ctx->vacc, ctx->vf[2], ops::vbc(ctx->vf[3], 3u), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMADDi, 0xF, 0, 2, 1),
         "ctx->vf[1] = ops::vmadd(ctx->vf[1], ctx->vacc, ctx->vf[2], ops::vsplat(ctx->vi[21]), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S1(s1::VMAX, 0xF, 3, 2, 1), "ctx->vf[1] = ops::vmax(ctx->vf[1], ctx->vf[2], ctx->vf[3], 15u);"},
        {S1(s1::VMINIi, 0xF, 0, 2, 1), "ctx->vf[1] = ops::vmini(ctx->vf[1], ctx->vf[2], ops::vsplat(ctx->vi[21]), 15u);"},
        {S1(s1::VOPMSUB, 0xE, 3, 2, 1),
         "ctx->vf[1] = ops::vopmsub(ctx->vf[1], ctx->vacc, ctx->vf[2], ctx->vf[3], 14u, ctx->vi[17], ctx->vi[16]);"},
        {S2(s2::VADDA, 0xF, 3, 2), "ctx->vacc = ops::vadd(ctx->vacc, ctx->vf[2], ctx->vf[3], 15u, ctx->vi[17], ctx->vi[16]);"},
        {S2(s2::VMULAbc, 0xF, 3, 2),
         "ctx->vacc = ops::vmul(ctx->vacc, ctx->vf[2], ops::vbc(ctx->vf[3], 0u), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S2(s2::VMADDAq, 0xF, 0, 2),
         "ctx->vacc = ops::vmadd(ctx->vacc, ctx->vacc, ctx->vf[2], ops::vsplat(ctx->vi[22]), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S2(s2::VMSUBAi, 0xF, 0, 2),
         "ctx->vacc = ops::vmsub(ctx->vacc, ctx->vacc, ctx->vf[2], ops::vsplat(ctx->vi[21]), 15u, ctx->vi[17], ctx->vi[16]);"},
        {S2(s2::VOPMULA, 0xE, 3, 2), "ctx->vacc = ops::vopmula(ctx->vacc, ctx->vf[2], ctx->vf[3], 14u, ctx->vi[17], ctx->vi[16]);"},
        {S2(s2::VITOF4, 0xF, 3, 2), "ctx->vf[3] = ops::vitof(ctx->vf[3], ctx->vf[2], 15u, 4u);"},
        {S2(s2::VFTOI15, 0xF, 3, 2), "ctx->vf[3] = ops::vftoi(ctx->vf[3], ctx->vf[2], 15u, 15u);"},
        {S2(s2::VABS, 0xF, 3, 2), "ctx->vf[3] = ops::vabs(ctx->vf[3], ctx->vf[2], 15u);"},
        {S2(s2::VMOVE, 0xA, 3, 2), "ctx->vf[3] = ops::vmerge(ctx->vf[3], ctx->vf[2], 10u);"},
        {S2(s2::VMR32, 0xF, 3, 2), "ctx->vf[3] = ops::vmr32(ctx->vf[3], ctx->vf[2], 15u);"},
        {S2(s2::VCLIP, 0xE, 3, 2), "ctx->vi[18] = ops::vclip(ctx->vi[18], ctx->vf[2], ctx->vf[3].w[3]);"},
        {S2(s2::VLQI, 0xF, 3, 2), "ctx->vf[3] = ops::vmerge(ctx->vf[3], ops::vu0_load(ctx->vu0_mem, ctx->vi[2]), 15u);"},
        {S2(s2::VLQI, 0xF, 3, 2), "ctx->vi[2] = ops::vi_inc(ctx->vi[2]);"},
        {S2(s2::VLQD, 0xF, 3, 2), "ctx->vi[2] = ops::vi_dec(ctx->vi[2]);"},
        {S2(s2::VSQI, 0xF, 3, 2), "ops::vu0_store(ctx->vu0_mem, ctx->vi[3], ctx->vf[2], 15u);"},
        {S2(s2::VSQD, 0xF, 3, 2), "ctx->vi[3] = ops::vi_dec(ctx->vi[3]);"},
        {S2(s2::VILWR, 8, 3, 2), "ctx->vi[3] = ops::vilwr(ctx->vu0_mem, ctx->vi[2], 8u);"},
        {S2(s2::VISWR, 8, 3, 2), "ops::viswr(ctx->vu0_mem, ctx->vi[2], ctx->vi[3], 8u);"},
        {FDIV(s2::VDIV, 2, 1, 3, 2), "ctx->vi[22] = ops::vdiv(ctx->vf[2].w[1], ctx->vf[3].w[2], ctx->vi[16]);"},
        {FDIV(s2::VSQRT, 0, 0, 3, 3), "ctx->vi[22] = ops::vsqrt(ctx->vf[3].w[3], ctx->vi[16]);"},
        {FDIV(s2::VRSQRT, 2, 0, 3, 0), "ctx->vi[22] = ops::vrsqrt(ctx->vf[2].w[0], ctx->vf[3].w[0], ctx->vi[16]);"},
        {S2(s2::VMTIR, 2, 3, 2), "ctx->vi[3] = ops::vmtir(ctx->vf[2].w[2]);"},
        {S2(s2::VMFIR, 0xF, 3, 2), "ctx->vf[3] = ops::vmfir(ctx->vf[3], ctx->vi[2], 15u);"},
        {S2(s2::VRNEXT, 0xF, 3, 0), "ctx->vi[20] = ops::vrnext(ctx->vi[20]);"},
        {S2(s2::VRGET, 0xF, 3, 0), "ctx->vf[3] = ops::vrget(ctx->vf[3], ctx->vi[20], 15u);"},
        {S2(s2::VRINIT, 1, 0, 2), "ctx->vi[20] = ops::vrinit(ctx->vf[2].w[1]);"},
        {S2(s2::VRXOR, 3, 0, 2), "ctx->vi[20] = ops::vrxor(ctx->vi[20], ctx->vf[2].w[3]);"},
        {VI(s1::VIADD, 1, 2, 3), "ctx->vi[1] = ops::viadd(ctx->vi[2], ctx->vi[3]);"},
        {VI(s1::VISUB, 1, 2, 3), "ctx->vi[1] = ops::visub(ctx->vi[2], ctx->vi[3]);"},
        {VI(s1::VIAND, 1, 2, 3), "ctx->vi[1] = ops::viand(ctx->vi[2], ctx->vi[3]);"},
        {VI(s1::VIOR, 1, 0, 0), "ctx->vi[1] = ops::vior(0u, 0u);"},
        {VIADDI(3, 2, -1), "ctx->vi[3] = ops::viaddi(ctx->vi[2], -1);"},
        {VI(s1::VIADD, 0, 2, 3), "// write to vi0 dropped"},
        {S1(s1::VADD, 0xF, 3, 0, 0), "(void)ops::vadd(ops::kVf0, ops::kVf0, ctx->vf[3], 15u, ctx->vi[17], ctx->vi[16]);"},
        {XFER(c2::QMFC2, 2, 1), "ctx->gpr[2] = ctx->vf[1];"},
        {XFER(c2::QMFC2, 2, 0), "ctx->gpr[2] = ops::kVf0;"},
        {XFER(c2::QMTC2, 2, 1, true), "ctx->vf[1] = ctx->gpr[2];"},
        {XFER(c2::CFC2, 2, 16), "ctx->gpr[2].d[0] = ops::sext32(ops::cfc2(ctx->vi, 16u));"},
        {XFER(c2::CTC2, 2, 21), "ops::ctc2(ctx->vi, 21u, u32(ctx->gpr[2].d[0]));"},
        {LQC2(1, 4, 16), "ctx->vf[1] = rt::mem_read128(ctx, ea, 1u);"},  // + the block's cycles so far (#61)
        {SQC2(1, 4, -16), "rt::mem_write128(ctx, ea, ctx->vf[1], 1u);"},
        {kVnop, "// 0x00300000: 4a0002ff"},
        {S2(s2::VWAITQ, 0, 0, 0), "// 0x00300000: 4a0003bf"},
    };
    for (const E& e : rows) {
        INFO(e.want);
        const std::string text = emit_words({e.word});
        INFO(text);
        CHECK(has(text, e.want));
        CHECK(!has(text, "hand over to the interpreter"));
    }
    CHECK(has(emit_words({LQC2(1, 4, 16)}), "const u32 ea = u32(ctx->gpr[4].d[0]) + 16u;"));
    const std::string sq = emit_words({SQC2(1, 4, -16)});
    CHECK(has(sq, "const u32 ea = u32(ctx->gpr[4].d[0]) + u32(-16);"));
    CHECK(has(sq, "if (ctx->exited || ctx->cycles + 3u > ctx->next_event) {"));  // exit port, or an event due in the block: sqc2 + jr + slot (#61, #68)
    // Order inside VLQD: decrement, then load through the new address; VLQI the other way.
    const std::string lqd = emit_words({S2(s2::VLQD, 0xF, 3, 2)});
    CHECK(lqd.find("ops::vi_dec") < lqd.find("ops::vu0_load"));
    const std::string lqi = emit_words({S2(s2::VLQI, 0xF, 3, 2)});
    CHECK(lqi.find("ops::vu0_load") < lqi.find("ops::vi_inc"));
    const std::string rn = emit_words({S2(s2::VRNEXT, 0xF, 3, 0)});
    CHECK(rn.find("ops::vrnext") < rn.find("ops::vrget"));
}

TEST_CASE("vu0: BC2 translates; VCALLMS and CTC2 to CMSAR1/FBRST hand over") {
    const u32 addiu = mk_itype(opc::ADDIU, 2, 2, 1);
    for (const u32 cond : {c2::BC2F, c2::BC2T, c2::BC2FL, c2::BC2TL}) {
        INFO("bc2 cond ", cond);
        const std::string text = emit_words({BC2(cond, 2), kNop, addiu});
        const bool neg = cond == c2::BC2F || cond == c2::BC2FL;
        CHECK(has(text, neg ? "const bool cond = !ops::vu0_busy(ctx->vi[29]);" : "const bool cond = ops::vu0_busy(ctx->vi[29]);"));
        CHECK(!has(text, "hand over to the interpreter"));
    }
    // A COP2 op in a BC2 slot is emitted inside the branch.
    const std::string slot = emit_words({BC2(c2::BC2F, 2), S1(s1::VADD, 0xF, 3, 2, 1), addiu});
    CHECK(has(slot, "ops::vadd("));
    CHECK(!has(slot, "hand over to the interpreter"));
    // VCALLMS: the block hands over at its pc.
    const std::string ms = emit_words({kNop, kVcallms0});
    CHECK(has(ms, "RECOMP_RETURN_TO(ctx, 0x00300004u);"));
    // CTC2 to CMSAR1 / FBRST: mid-block hand-over at that pc.
    for (const u32 reg : {31u, 28u}) {
        const std::string t = emit_words({kNop, XFER(c2::CTC2, 2, reg)});
        CHECK(has(t, "hand over to the interpreter: CTC2 to CMSAR1/FBRST"));
        CHECK(has(t, "RECOMP_RETURN_TO(ctx, 0x00300004u);"));
    }
}

TEST_CASE("vu0: a function with every COP2 macro op and BC2 form compiles under -Wall -Wextra -Werror") {
    std::vector<u32> words;
    const u32 F = 0xF;
    for (u32 fn = 0; fn < 0x3C; ++fn) {  // every special1 row but VCALLMS/VCALLMSR (block ends)
        if (fn == s1::VCALLMS || fn == s1::VCALLMSR) continue;
        const u32 w = S1(fn, F, 3, 2, 1);
        if (r5900::decode(w).op == r5900::Op::Invalid) continue;
        words.push_back(w);
    }
    for (u32 idx = 0; idx < 0x44; ++idx) {  // every special2 row
        const u32 w = S2(idx, F, 3, 2);
        if (r5900::decode(w).op == r5900::Op::Invalid) continue;
        words.push_back(w);
    }
    for (const u32 w : {XFER(c2::QMFC2, 2, 1), XFER(c2::QMTC2, 2, 1), XFER(c2::CFC2, 2, 16), XFER(c2::CTC2, 2, 21),
                        XFER(c2::QMFC2, 0, 0), XFER(c2::CFC2, 0, 1), LQC2(1, 4, 16), SQC2(0, 4, -16),
                        S1(s1::VADD, F, 3, 2, 0), VI(s1::VIADD, 0, 2, 3), S2(s2::VLQI, F, 0, 0)}) {
        words.push_back(w);
    }
    for (const u32 cond : {c2::BC2F, c2::BC2T, c2::BC2FL, c2::BC2TL}) {
        words.push_back(BC2(cond, 2));
        words.push_back(S1(s1::VMUL, F, 3, 2, 1));  // COP2 in the slot
        words.push_back(mk_itype(opc::ADDIU, 2, 2, 1));
    }
    const u32 base = 0x00300000u;
    const ir::IrFunction fn = lift_fn(base, words, "vu0_every_op");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    words.push_back(0x03E00008u);
    words.push_back(kNop);
    const Image img = make_image(base, words);

    const fs::path dir = fs::temp_directory_path() / "recomp_vu0_test_compile";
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
    CHECK_MESSAGE(rc == 0, ("host compile of the emitted COP2 TU failed (rc=" + std::to_string(rc) + "): " + cmd));
    if (rc == 0) fs::remove_all(dir);
}
