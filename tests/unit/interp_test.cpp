// Fallback interpreter: hand-assembled sequences run from RAM at 0x00100000, then registers,
// HI/LO, memory, pc and the cycle clock are checked. Expected values are written out by hand
// (never computed with the interpreter's own formulas) so the tests are an independent oracle.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <initializer_list>

#include "lift/r5900/ee_decode.h"
#include "ps2/interp.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/mem.h"
#include "support/asm.h"

using namespace recomp;
using namespace recomp::rt;
using recomp::test::mk_itype;
using recomp::test::mk_jtype;
using recomp::test::mk_rtype;

namespace {

namespace opc = ps2::ee::opc;
namespace sp = ps2::ee::opc::special;
namespace ri = ps2::ee::opc::regimm;

constexpr u32 kBase = 0x00100000u;  // program
constexpr u32 kData = 0x00200000u;  // scratch data
constexpr u32 kNop = 0u;
constexpr u32 kBreak = mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK);  // program terminator

// ---- readable packers on top of asm.h (register order as in assembler syntax) ----
/// SPECIAL three-register: `fn rd, rs, rt`.
constexpr u32 R(u32 fn, u32 rd, u32 rs, u32 rt) { return mk_rtype(opc::SPECIAL, rs, rt, rd, 0, fn); }
/// SPECIAL immediate shift: `fn rd, rt, sa`.
constexpr u32 SH(u32 fn, u32 rd, u32 rt, u32 sa) { return mk_rtype(opc::SPECIAL, 0, rt, rd, sa, fn); }
/// Immediate ALU: `op rt, rs, imm`.
constexpr u32 I(u32 op, u32 rt, u32 rs, s32 imm) { return mk_itype(op, rs, rt, imm); }
/// Load/store: `op rt, off(base)`.
constexpr u32 M(u32 op, u32 rt, u32 base, s32 off) { return mk_itype(op, base, rt, off); }
/// Branch: `op rs, rt, off` (offset in words from the delay slot).
constexpr u32 B(u32 op, u32 rs, u32 rt, s32 off) { return mk_itype(op, rs, rt, off); }
/// REGIMM branch/trap/SA: `sub rs, off`.
constexpr u32 RI(u32 sub, u32 rs, s32 off) { return mk_itype(opc::REGIMM, rs, sub, off); }
/// MMI three-register: `fn rd, rs, rt` (funct in the low bits, sub-op in sa when needed).
constexpr u32 MMI(u32 fn, u32 rd, u32 rs, u32 rt, u32 sub = 0) {
    return mk_rtype(opc::MMI, rs, rt, rd, sub, fn);
}
constexpr u32 J(u32 addr) { return mk_jtype(opc::J, addr >> 2); }
constexpr u32 JAL(u32 addr) { return mk_jtype(opc::JAL, addr >> 2); }
constexpr u32 LI(u32 rt, s32 imm) { return I(opc::ADDIU, rt, 0, imm); }

// Sanity anchors: encodings known independently from toolchain output (see r5900_vectors.inc).
static_assert(I(opc::ADDIU, 29, 29, -16) == 0x27BDFFF0u);
static_assert(M(opc::LW, 31, 29, 28) == 0x8FBF001Cu);
static_assert(mk_itype(opc::LUI, 0, 2, 0x1234) == 0x3C021234u);
static_assert(R(sp::JR, 0, 31, 0) == 0x03E00008u);
static_assert(J(0x00100000u) == 0x08040000u);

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
    void load(std::initializer_list<u32> words, u32 at = kBase) {
        for (u32 w : words) {
            mem_write32(ctx, at, w);
            at += 4;
        }
    }
    /// Runs until BREAK (exit 251) or `max` steps and returns the step count.
    u64 run(u64 max = 10000) { return ps2::interp_run(ctx, max); }
    u64 r(u32 i) const { return ctx->gpr[i].d[0]; }
    u64 rhi(u32 i) const { return ctx->gpr[i].d[1]; }
    void set(u32 i, u64 v) { ctx->gpr[i].d[0] = v; }
    void set_hi(u32 i, u64 v) { ctx->gpr[i].d[1] = v; }
};

/// Every program below ends in BREAK: this proves it ran to the end and where it stopped.
void check_ended_at(const Cpu& c, u32 break_pc) {
    CHECK(c.ctx->exited);
    CHECK(c.ctx->exit_code == 251);
    CHECK(c.ctx->pc == break_pc + 4);
}

}  // namespace

// ============================================================================ ALU, 32/64-bit

TEST_CASE("interp: gpr[0] stays zero after every kind of write") {
    Cpu c;
    c.set(1, 7);
    mem_write64(c.ctx, kData, 0x1122334455667788ull);
    c.set(2, kData);
    c.load({
        LI(0, 5),                              // addiu $0,$0,5
        mk_itype(opc::LUI, 0, 0, 0x1234),      // lui $0,0x1234
        R(sp::OR, 0, 1, 1),                    // or $0,$1,$1
        I(opc::DADDIU, 0, 0, -1),              // daddiu $0,$0,-1
        M(opc::LD, 0, 2, 0),                   // ld $0,0($2)
        M(opc::LQ, 0, 2, 0),                   // lq $0,0($2)
        R(sp::MULT, 0, 1, 1),                  // mult $0,$1,$1 (rd = $0: no copy)
        R(sp::JALR, 0, 2, 0),                  // jalr $0,$2 -> link into $0 (dropped)
        kNop,
    });
    mem_write32(c.ctx, kData, kBreak);  // jalr lands here
    c.run();
    CHECK(c.r(0) == 0);
    CHECK(c.rhi(0) == 0);
    CHECK(c.r(1) == 7);
    CHECK(c.ctx->lo.d[0] == 49);
    check_ended_at(c, kData);
}

TEST_CASE("interp: 32-bit results are sign-extended into d[0]; d[1] is untouched") {
    Cpu c;
    c.set(1, 0x7FFFFFFFu);
    c.set_hi(1, 0xDEADBEEFDEADBEEFull);
    c.set_hi(2, 0x0123456789ABCDEFull);
    c.set_hi(3, 0xFEDCBA9876543210ull);
    c.set(5, 0x0000000100000001ull);  // upper 32 bits of the source are ignored by 32-bit ops
    c.set(6, 1);
    c.load({
        I(opc::ADDIU, 2, 1, 1),   // addiu $2,$1,1  -> 0x80000000 sign-extended
        R(sp::ADDU, 3, 1, 1),     // addu $3,$1,$1  -> 0xFFFFFFFE
        R(sp::SUBU, 4, 0, 6),     // subu $4,$0,$6  -> -1
        R(sp::ADDU, 7, 5, 0),     // addu $7,$5,$0  -> 1 (only the low 32 bits count)
        I(opc::ADDI, 8, 1, -1),   // addi $8,$1,-1  -> 0x7FFFFFFE
        R(sp::ADD, 9, 2, 2),      // add $9,$2,$2   -> 0 (wraps; no overflow trap)
        R(sp::SUB, 10, 2, 6),     // sub $10,$2,$6  -> 0x7FFFFFFF
        kBreak,
    });
    c.run();
    CHECK(c.r(2) == 0xFFFFFFFF80000000ull);
    CHECK(c.rhi(2) == 0x0123456789ABCDEFull);
    CHECK(c.r(3) == 0xFFFFFFFFFFFFFFFEull);
    CHECK(c.rhi(3) == 0xFEDCBA9876543210ull);
    CHECK(c.r(4) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(7) == 1);
    CHECK(c.r(8) == 0x7FFFFFFEull);
    CHECK(c.r(9) == 0);
    CHECK(c.r(10) == 0x7FFFFFFFull);
    CHECK(c.rhi(1) == 0xDEADBEEFDEADBEEFull);  // sources are never modified
    CHECK(c.ctx->cycles == 8);
    check_ended_at(c, kBase + 7 * 4);
}

TEST_CASE("interp: 64-bit dadd/dsub family carries across bit 31") {
    Cpu c;
    c.set(1, 0x00000000FFFFFFFFull);
    c.set(2, 1);
    c.set(3, 0x8000000000000000ull);
    c.load({
        R(sp::DADDU, 4, 1, 2),         // 0x1_0000_0000
        R(sp::DADD, 5, 1, 1),          // 0x1_FFFF_FFFE
        R(sp::DSUBU, 6, 0, 2),         // -1
        R(sp::DSUB, 7, 3, 2),          // 0x7FFF_FFFF_FFFF_FFFF
        I(opc::DADDIU, 8, 1, -1),      // 0xFFFF_FFFE (no sign extension of the result)
        I(opc::DADDI, 9, 3, -1),       // 0x7FFF_FFFF_FFFF_FFFF
        I(opc::DADDIU, 10, 0, -32768), // 0xFFFF_FFFF_FFFF_8000
        kBreak,
    });
    c.run();
    CHECK(c.r(4) == 0x0000000100000000ull);
    CHECK(c.r(5) == 0x00000001FFFFFFFEull);
    CHECK(c.r(6) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(7) == 0x7FFFFFFFFFFFFFFFull);
    CHECK(c.r(8) == 0x00000000FFFFFFFEull);
    CHECK(c.r(9) == 0x7FFFFFFFFFFFFFFFull);
    CHECK(c.r(10) == 0xFFFFFFFFFFFF8000ull);
}

TEST_CASE("interp: lui/ori/andi/xori and the 64-bit logic ops") {
    Cpu c;
    c.set(8, 0xF0F0F0F0F0F0F0F0ull);
    c.set(9, 0x0FF00FF00FF00FF0ull);
    c.load({
        mk_itype(opc::LUI, 0, 1, 0x8000 - 0x10000),  // lui $1,0x8000 -> sign-extended
        I(opc::ORI, 2, 1, 0xFFFF - 0x10000),         // ori $2,$1,0xffff (zero-extended imm)
        I(opc::ANDI, 3, 2, 0xF00F - 0x10000),        // andi $3,$2,0xf00f
        I(opc::XORI, 4, 1, 0xFFFF - 0x10000),        // xori $4,$1,0xffff
        R(sp::NOR, 5, 0, 0),                         // nor $5,$0,$0 -> all ones
        R(sp::AND, 6, 8, 9),
        R(sp::OR, 7, 8, 9),
        R(sp::XOR, 10, 8, 9),
        R(sp::NOR, 11, 8, 9),
        mk_itype(opc::LUI, 0, 12, 0x1234),           // lui $12,0x1234
        I(opc::ORI, 13, 12, 0x5678),                 // ori $13,$12,0x5678
        kBreak,
    });
    c.run();
    CHECK(c.r(1) == 0xFFFFFFFF80000000ull);
    CHECK(c.r(2) == 0xFFFFFFFF8000FFFFull);
    CHECK(c.r(3) == 0x000000000000F00Full);
    CHECK(c.r(4) == 0xFFFFFFFF8000FFFFull);
    CHECK(c.r(5) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(6) == 0x00F000F000F000F0ull);
    CHECK(c.r(7) == 0xFFF0FFF0FFF0FFF0ull);
    CHECK(c.r(10) == 0xFF00FF00FF00FF00ull);
    CHECK(c.r(11) == 0x000F000F000F000Full);
    CHECK(c.r(12) == 0x0000000012340000ull);
    CHECK(c.r(13) == 0x0000000012345678ull);
}

TEST_CASE("interp: slt/sltu/slti/sltiu compare the full 64 bits") {
    Cpu c;
    c.set(1, 0xFFFFFFFFFFFFFFFFull);  // -1
    c.set(2, 1);
    c.set(8, 0x0000000100000000ull);  // +4G: positive as 64-bit
    c.set(9, 0x00000000FFFFFFFFull);  // 4G-1: positive as 64-bit (would be -1 as 32-bit)
    c.load({
        R(sp::SLT, 3, 1, 2),          // -1 < 1           -> 1
        R(sp::SLTU, 4, 1, 2),         // 0xFF..FF < 1     -> 0
        I(opc::SLTI, 5, 1, 0),        // -1 < 0           -> 1
        I(opc::SLTIU, 6, 1, -1),      // 0xFF..FF < 0xFF..FF -> 0
        I(opc::SLTIU, 7, 2, -1),      // 1 < 0xFF..FF     -> 1
        R(sp::SLT, 10, 8, 9),         // 4G < 4G-1        -> 0 (64-bit compare)
        R(sp::SLT, 11, 9, 8),         // 4G-1 < 4G        -> 1
        R(sp::SLTU, 12, 9, 8),        //                  -> 1
        I(opc::SLTI, 13, 9, -1),      // 4G-1 < -1        -> 0
        R(sp::SLT, 14, 2, 2),         // 1 < 1            -> 0
        kBreak,
    });
    c.run();
    CHECK(c.r(3) == 1);
    CHECK(c.r(4) == 0);
    CHECK(c.r(5) == 1);
    CHECK(c.r(6) == 0);
    CHECK(c.r(7) == 1);
    CHECK(c.r(10) == 0);
    CHECK(c.r(11) == 1);
    CHECK(c.r(12) == 1);
    CHECK(c.r(13) == 0);
    CHECK(c.r(14) == 0);
}

// ================================================================================== shifts

TEST_CASE("interp: 32-bit shifts by 0/31 and variable amounts masked to 5 bits") {
    Cpu c;
    c.set(1, 0xFFFFFFFF80000001ull);  // 0x80000001 as a 32-bit value
    c.set(20, 32);                    // masked to 0
    c.set(21, 63);                    // masked to 31
    c.set(22, 0x0000000100000001ull); // masked to 1 (only the low 5 bits count)
    c.load({
        SH(sp::SLL, 2, 1, 0),
        SH(sp::SLL, 3, 1, 31),
        SH(sp::SRL, 4, 1, 31),
        SH(sp::SRL, 5, 1, 0),
        SH(sp::SRA, 6, 1, 31),
        SH(sp::SRA, 7, 1, 1),
        R(sp::SLLV, 8, 20, 1),   // sllv rd, rt, rs: mk_rtype rs=shift amount -> R(fn, rd, rs, rt)
        R(sp::SRLV, 9, 21, 1),
        R(sp::SRAV, 10, 21, 1),
        R(sp::SRLV, 11, 22, 1),
        R(sp::SLLV, 12, 21, 1),
        SH(sp::SLL, 13, 1, 4),
        kBreak,
    });
    c.run();
    CHECK(c.r(2) == 0xFFFFFFFF80000001ull);   // sll 0
    CHECK(c.r(3) == 0xFFFFFFFF80000000ull);   // sll 31: bit 0 -> bit 31, sign-extended
    CHECK(c.r(4) == 0x0000000000000001ull);   // srl 31
    CHECK(c.r(5) == 0xFFFFFFFF80000001ull);   // srl 0: still sign-extended from bit 31
    CHECK(c.r(6) == 0xFFFFFFFFFFFFFFFFull);   // sra 31
    CHECK(c.r(7) == 0xFFFFFFFFC0000000ull);   // sra 1
    CHECK(c.r(8) == 0xFFFFFFFF80000001ull);   // sllv by 32 -> 0
    CHECK(c.r(9) == 0x0000000000000001ull);   // srlv by 63 -> 31
    CHECK(c.r(10) == 0xFFFFFFFFFFFFFFFFull);  // srav by 63 -> 31
    CHECK(c.r(11) == 0x0000000040000000ull);  // srlv by 1
    CHECK(c.r(12) == 0xFFFFFFFF80000000ull);  // sllv by 31
    CHECK(c.r(13) == 0x0000000000000010ull);  // sll 4: 0x80000001 << 4 = 0x10 (bit 31 shifted out)
}

TEST_CASE("interp: 64-bit shifts incl. the 32 variants and variable amounts masked to 6 bits") {
    Cpu c;
    c.set(1, 0x8000000000000001ull);
    c.set(20, 64);  // masked to 0
    c.set(21, 63);
    c.set(22, 32);
    c.set(23, 31);
    c.load({
        SH(sp::DSLL, 2, 1, 0),
        SH(sp::DSLL, 3, 1, 31),
        SH(sp::DSRL, 4, 1, 31),
        SH(sp::DSRA, 5, 1, 31),
        SH(sp::DSLL32, 6, 1, 0),    // << 32
        SH(sp::DSLL32, 7, 1, 31),   // << 63
        SH(sp::DSRL32, 8, 1, 0),    // >> 32
        SH(sp::DSRL32, 9, 1, 31),   // >> 63
        SH(sp::DSRA32, 10, 1, 0),   // >> 32 arithmetic
        SH(sp::DSRA32, 11, 1, 31),  // >> 63 arithmetic
        R(sp::DSLLV, 12, 20, 1),    // by 64 -> 0
        R(sp::DSRLV, 13, 21, 1),    // by 63
        R(sp::DSRAV, 14, 21, 1),    // by 63
        R(sp::DSLLV, 15, 22, 1),    // by 32
        R(sp::DSRLV, 16, 23, 1),    // by 31
        R(sp::DSRAV, 17, 22, 1),    // by 32
        R(sp::DSLLV, 18, 21, 1),    // by 63
        kBreak,
    });
    c.run();
    CHECK(c.r(2) == 0x8000000000000001ull);
    CHECK(c.r(3) == 0x0000000080000000ull);
    CHECK(c.r(4) == 0x0000000100000000ull);
    CHECK(c.r(5) == 0xFFFFFFFF00000000ull);
    CHECK(c.r(6) == 0x0000000100000000ull);
    CHECK(c.r(7) == 0x8000000000000000ull);
    CHECK(c.r(8) == 0x0000000080000000ull);
    CHECK(c.r(9) == 0x0000000000000001ull);
    CHECK(c.r(10) == 0xFFFFFFFF80000000ull);
    CHECK(c.r(11) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(12) == 0x8000000000000001ull);
    CHECK(c.r(13) == 0x0000000000000001ull);
    CHECK(c.r(14) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(15) == 0x0000000100000000ull);
    CHECK(c.r(16) == 0x0000000100000000ull);
    CHECK(c.r(17) == 0xFFFFFFFF80000000ull);
    CHECK(c.r(18) == 0x8000000000000000ull);
}

TEST_CASE("interp: movz/movn move all 64 bits on the 64-bit condition") {
    Cpu c;
    c.set(1, 0x123456789ABCDEF0ull);
    c.set(2, 0);
    c.set(3, 0x0000000100000000ull);  // non-zero only above bit 31
    c.set(4, 99);
    c.set(5, 99);
    c.set(6, 99);
    c.set(7, 99);
    c.load({
        R(sp::MOVZ, 4, 1, 2),  // rt == 0 -> move
        R(sp::MOVN, 5, 1, 2),  // rt == 0 -> keep
        R(sp::MOVN, 6, 1, 3),  // rt != 0 (64-bit) -> move
        R(sp::MOVZ, 7, 1, 3),  // keep
        kBreak,
    });
    c.run();
    CHECK(c.r(4) == 0x123456789ABCDEF0ull);
    CHECK(c.r(5) == 99);
    CHECK(c.r(6) == 0x123456789ABCDEF0ull);
    CHECK(c.r(7) == 99);
}

// ============================================================================ mult / div

TEST_CASE("interp: mult/multu write hi/lo sign-extended and copy lo into rd; mfhi/mflo/mthi/mtlo") {
    Cpu c;
    c.set(1, 0xFFFFFFFFFFFFFFFEull);  // -2
    c.set(2, 3);
    c.set(7, 0xAAAAAAAAAAAAAAAAull);
    c.set(8, 0x5555555555555555ull);
    c.load({
        R(sp::MULT, 3, 1, 2),   // -2 * 3 = -6: lo = -6, hi = -1, $3 = -6
        R(sp::MFHI, 4, 0, 0),
        R(sp::MFLO, 5, 0, 0),
        R(sp::MULTU, 6, 1, 2),  // 0xFFFFFFFE * 3 = 0x2_FFFF_FFFA: lo = 0xFFFFFFFA (sext), hi = 2
        R(sp::MFHI, 9, 0, 0),
        R(sp::MFLO, 10, 0, 0),
        R(sp::MTHI, 0, 7, 0),   // mthi $7
        R(sp::MTLO, 0, 8, 0),   // mtlo $8
        R(sp::MFHI, 11, 0, 0),
        R(sp::MFLO, 12, 0, 0),
        kBreak,
    });
    c.run();
    CHECK(c.r(3) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(4) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(5) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(6) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(9) == 2);
    CHECK(c.r(10) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(11) == 0xAAAAAAAAAAAAAAAAull);
    CHECK(c.r(12) == 0x5555555555555555ull);
    CHECK(c.ctx->hi.d[1] == 0);  // pipeline 1 untouched
    CHECK(c.ctx->lo.d[1] == 0);
    CHECK(c.ctx->cycles == 4 + 1 + 1 + 4 + 1 + 1 + 1 + 1 + 1 + 1 + 1);
}

TEST_CASE("interp: div/divu incl. divide by zero and INT_MIN / -1") {
    Cpu c;
    c.set(1, 7);
    c.set(2, 0xFFFFFFFFFFFFFFFEull);  // -2
    c.set(3, 0xFFFFFFFFFFFFFFF9ull);  // -7
    c.set(4, 0xFFFFFFFF80000000ull);  // INT_MIN
    c.set(5, 0xFFFFFFFFFFFFFFFFull);  // -1
    c.set(6, 0x00000000FFFFFFFFull);
    c.set(7, 2);
    c.load({
        R(sp::DIV, 0, 1, 2),    // 7 / -2 = -3 rem 1
        R(sp::MFLO, 10, 0, 0),
        R(sp::MFHI, 11, 0, 0),
        R(sp::DIV, 0, 1, 0),    // 7 / 0: lo = -1, hi = 7
        R(sp::MFLO, 12, 0, 0),
        R(sp::MFHI, 13, 0, 0),
        R(sp::DIV, 0, 3, 0),    // -7 / 0: lo = 1, hi = -7
        R(sp::MFLO, 14, 0, 0),
        R(sp::MFHI, 15, 0, 0),
        R(sp::DIV, 0, 4, 5),    // INT_MIN / -1: lo = INT_MIN, hi = 0
        R(sp::MFLO, 16, 0, 0),
        R(sp::MFHI, 17, 0, 0),
        R(sp::DIVU, 0, 6, 7),   // 0xFFFFFFFF / 2 = 0x7FFFFFFF rem 1
        R(sp::MFLO, 18, 0, 0),
        R(sp::MFHI, 19, 0, 0),
        R(sp::DIVU, 0, 1, 0),   // 7 /u 0: lo = 0xFFFFFFFF (sext), hi = 7
        R(sp::MFLO, 20, 0, 0),
        R(sp::MFHI, 21, 0, 0),
        R(sp::DIV, 0, 3, 7),    // -7 / 2 = -3 rem -1 (truncates toward zero)
        R(sp::MFLO, 22, 0, 0),
        R(sp::MFHI, 23, 0, 0),
        kBreak,
    });
    c.run();
    CHECK(c.r(10) == 0xFFFFFFFFFFFFFFFDull);
    CHECK(c.r(11) == 1);
    CHECK(c.r(12) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(13) == 7);
    CHECK(c.r(14) == 1);
    CHECK(c.r(15) == 0xFFFFFFFFFFFFFFF9ull);
    CHECK(c.r(16) == 0xFFFFFFFF80000000ull);
    CHECK(c.r(17) == 0);
    CHECK(c.r(18) == 0x000000007FFFFFFFull);
    CHECK(c.r(19) == 1);
    CHECK(c.r(20) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(21) == 7);
    CHECK(c.r(22) == 0xFFFFFFFFFFFFFFFDull);
    CHECK(c.r(23) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.ctx->cycles == 7 * 37 + 14 + 1);
}

TEST_CASE("interp: mult1/div1/madd1 use the HI1/LO1 lanes; mfhi1/mflo1/mthi1/mtlo1") {
    namespace mm = ps2::ee::opc::mmi;
    Cpu c;
    c.ctx->hi.d[0] = 0x1111111111111111ull;  // classic lane must survive untouched
    c.ctx->lo.d[0] = 0x2222222222222222ull;
    c.set(1, 0xFFFFFFFFFFFFFFFEull);  // -2
    c.set(2, 3);
    c.set(3, 7);
    c.set(8, 0xAAAAAAAAAAAAAAAAull);
    c.set(9, 0x5555555555555555ull);
    c.load({
        MMI(mm::MULT1, 4, 1, 2),    // lo1 = -6, hi1 = -1, $4 = -6
        MMI(mm::MFHI1, 5, 0, 0),
        MMI(mm::MFLO1, 6, 0, 0),
        MMI(mm::DIV1, 0, 3, 1),     // 7 / -2 = -3 rem 1 in lane 1
        MMI(mm::MFLO1, 10, 0, 0),
        MMI(mm::MFHI1, 11, 0, 0),
        MMI(mm::MULTU1, 12, 1, 2),  // lo1 = 0xFFFFFFFA (sext), hi1 = 2
        MMI(mm::MFHI1, 13, 0, 0),
        MMI(mm::DIVU1, 0, 3, 0),    // 7 /u 0 -> lo1 = 0xFFFFFFFF (sext), hi1 = 7
        MMI(mm::MFLO1, 14, 0, 0),
        MMI(mm::MFHI1, 15, 0, 0),
        MMI(mm::MTHI1, 0, 8, 0),
        MMI(mm::MTLO1, 0, 9, 0),
        MMI(mm::MADD1, 16, 2, 2),   // acc = hi1:lo1 low words = 0xAAAAAAAA_55555555 + 9
        MMI(mm::MFLO1, 17, 0, 0),
        MMI(mm::MFHI1, 18, 0, 0),
        kBreak,
    });
    c.run();
    CHECK(c.r(4) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(5) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(6) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(10) == 0xFFFFFFFFFFFFFFFDull);
    CHECK(c.r(11) == 1);
    CHECK(c.r(12) == 0xFFFFFFFFFFFFFFFAull);
    CHECK(c.r(13) == 2);
    CHECK(c.r(14) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(15) == 7);
    CHECK(c.r(16) == 0x000000005555555Eull);   // low word of acc + 9, sign-extended
    CHECK(c.r(17) == 0x000000005555555Eull);
    CHECK(c.r(18) == 0xFFFFFFFFAAAAAAAAull);   // high word, sign-extended
    CHECK(c.ctx->hi.d[0] == 0x1111111111111111ull);
    CHECK(c.ctx->lo.d[0] == 0x2222222222222222ull);
    CHECK(c.ctx->cycles == 4 + 1 + 1 + 37 + 1 + 1 + 4 + 1 + 37 + 1 + 1 + 1 + 1 + 4 + 1 + 1 + 1);
}

TEST_CASE("interp: madd/maddu accumulate into hi:lo (low words) and copy lo into rd") {
    namespace mm = ps2::ee::opc::mmi;
    Cpu c;
    c.set(1, 2);
    c.set(2, 3);
    c.set(3, 10);
    c.set(4, 0xFFFFFFFFFFFFFFF6ull);  // -10
    c.set(5, 0xFFFFFFFFFFFFFFFFull);  // -1
    c.set(6, 0x00000000FFFFFFFFull);
    c.set(7, 1);
    c.load({
        R(sp::MTHI, 0, 0, 0),
        R(sp::MTLO, 0, 3, 0),      // acc = 10
        MMI(mm::MADD, 8, 1, 2),    // 10 + 6 = 16
        R(sp::MFHI, 9, 0, 0),
        R(sp::MTHI, 0, 5, 0),      // hi = -1
        R(sp::MTLO, 0, 4, 0),      // lo = -10 -> acc = -10
        MMI(mm::MADD, 10, 1, 2),   // -10 + 6 = -4: lo = -4, hi = -1
        R(sp::MFHI, 11, 0, 0),
        R(sp::MTHI, 0, 7, 0),      // hi = 1
        R(sp::MTLO, 0, 0, 0),      // lo = 0 -> acc = 0x1_0000_0000
        MMI(mm::MADDU, 12, 6, 1),  // + 0xFFFFFFFF*2 = 0x2_FFFF_FFFE: lo = 0xFFFFFFFE, hi = 2
        R(sp::MFHI, 13, 0, 0),
        kBreak,
    });
    c.run();
    CHECK(c.r(8) == 16);
    CHECK(c.r(9) == 0);
    CHECK(c.r(10) == 0xFFFFFFFFFFFFFFFCull);
    CHECK(c.r(11) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(12) == 0xFFFFFFFFFFFFFFFEull);
    CHECK(c.r(13) == 2);
}

TEST_CASE("interp: mfsa/mtsa/mtsab/mtsah") {
    Cpu c;
    c.set(1, 0x12345678u);
    c.set(2, 5);
    c.load({
        R(sp::MTSA, 0, 1, 0),   // sa = 0x12345678 & 15 = 8 (SA is a 4-bit byte count)
        R(sp::MFSA, 3, 0, 0),
        RI(ri::MTSAB, 2, 3),    // sa = (5 ^ 3) & 15 = 6
        R(sp::MFSA, 4, 0, 0),
        RI(ri::MTSAH, 2, 1),    // sa = ((5 ^ 1) & 7) * 2 = 8
        R(sp::MFSA, 5, 0, 0),
        RI(ri::MTSAB, 0, 0x1F), // sa = 0x1F & 15 = 15
        R(sp::MFSA, 6, 0, 0),
        kBreak,
    });
    c.run();
    CHECK(c.r(3) == 8);
    CHECK(c.ctx->sa == 15);
    CHECK(c.r(4) == 6);
    CHECK(c.r(5) == 8);
    CHECK(c.r(6) == 15);
}

// ============================================================================ loads / stores

TEST_CASE("interp: aligned loads sign/zero-extend, stores take the low bytes") {
    Cpu c;
    mem_write64(c.ctx, kData, 0x80FF7F01FEDCBA98ull);  // bytes: 98 BA DC FE 01 7F FF 80
    c.set(1, kData);
    c.set(2, kData + 8);
    c.set(20, 0x0123456789ABCDEFull);
    c.load({
        M(opc::LB, 3, 1, 0),      // 0x98 -> -0x68
        M(opc::LBU, 4, 1, 0),     // 0x98
        M(opc::LH, 5, 1, 0),      // 0xBA98 -> negative
        M(opc::LHU, 6, 1, 0),
        M(opc::LW, 7, 1, 0),      // 0xFEDCBA98 -> negative
        M(opc::LWU, 8, 1, 0),
        M(opc::LD, 9, 1, 0),
        M(opc::LW, 10, 2, -4),    // negative offset: 0x80FF7F01
        M(opc::LB, 11, 2, -2),    // 0xFF -> -1
        M(opc::LB, 12, 2, -3),    // 0x7F
        M(opc::LH, 13, 1, 6),     // 0x80FF -> negative
        M(opc::SB, 20, 2, 0),     // 0xEF
        M(opc::SH, 20, 2, 2),     // 0xCDEF
        M(opc::SW, 20, 2, 4),     // 0x89ABCDEF
        M(opc::SD, 20, 2, 8),     // full
        kBreak,
    });
    c.run();
    CHECK(c.r(3) == 0xFFFFFFFFFFFFFF98ull);
    CHECK(c.r(4) == 0x0000000000000098ull);
    CHECK(c.r(5) == 0xFFFFFFFFFFFFBA98ull);
    CHECK(c.r(6) == 0x000000000000BA98ull);
    CHECK(c.r(7) == 0xFFFFFFFFFEDCBA98ull);
    CHECK(c.r(8) == 0x00000000FEDCBA98ull);
    CHECK(c.r(9) == 0x80FF7F01FEDCBA98ull);
    CHECK(c.r(10) == 0xFFFFFFFF80FF7F01ull);
    CHECK(c.r(11) == 0xFFFFFFFFFFFFFFFFull);
    CHECK(c.r(12) == 0x000000000000007Full);
    CHECK(c.r(13) == 0xFFFFFFFFFFFF80FFull);
    CHECK(mem_read8(c.ctx, kData + 8) == 0xEF);
    CHECK(mem_read8(c.ctx, kData + 9) == 0);
    CHECK(mem_read16(c.ctx, kData + 10) == 0xCDEF);
    CHECK(mem_read32(c.ctx, kData + 12) == 0x89ABCDEFu);
    CHECK(mem_read64(c.ctx, kData + 16) == 0x0123456789ABCDEFull);
}

TEST_CASE("interp: lq/sq ignore the low 4 address bits and move the full 128 bits") {
    Cpu c;
    c.ctx->gpr[1].d[0] = 0x1122334455667788ull;
    c.ctx->gpr[1].d[1] = 0x99AABBCCDDEEFF00ull;
    c.ctx->gpr[2].d[1] = 0xDEADDEADDEADDEADull;  // lq must overwrite this
    c.set(3, kData + 0x10);
    c.load({
        M(opc::SQ, 1, 3, 7),     // effective 0x...17 -> stored at 0x...10
        M(opc::LQ, 2, 3, 0xF),   // effective 0x...1F -> loaded from 0x...10
        M(opc::LQ, 4, 3, -1),    // effective 0x...0F -> loaded from 0x...00 (zeros)
        kBreak,
    });
    c.run();
    CHECK(mem_read64(c.ctx, kData + 0x10) == 0x1122334455667788ull);
    CHECK(mem_read64(c.ctx, kData + 0x18) == 0x99AABBCCDDEEFF00ull);
    CHECK(mem_read64(c.ctx, kData + 0x08) == 0);   // nothing spilled below
    CHECK(mem_read64(c.ctx, kData + 0x20) == 0);   // nothing spilled above
    CHECK(c.r(2) == 0x1122334455667788ull);
    CHECK(c.rhi(2) == 0x99AABBCCDDEEFF00ull);
    CHECK(c.r(4) == 0);
    CHECK(c.rhi(4) == 0);
}

TEST_CASE("interp: lwl/lwr on all four alignments (little-endian merge)") {
    // Memory bytes at kData: 11 22 33 44 55 66 77 88 -> aligned words 0x44332211, 0x88776655.
    const u64 kLwlExpect[4] = {0x0000000011AAAAAAull, 0x000000002211AAAAull,
                               0x00000000332211AAull, 0x0000000044332211ull};
    const u64 kLwrExpect[4] = {0x0000000044332211ull, 0xFFFFFFFFAA443322ull,
                               0xFFFFFFFFAAAA4433ull, 0xFFFFFFFFAAAAAA44ull};
    for (u32 b = 0; b < 4; ++b) {
        CAPTURE(b);
        Cpu c;
        mem_write64(c.ctx, kData, 0x8877665544332211ull);
        c.set(1, kData);
        c.set(2, 0xFFFFFFFFAAAAAAAAull);
        c.set(3, 0xFFFFFFFFAAAAAAAAull);
        c.load({M(opc::LWL, 2, 1, static_cast<s32>(b)), M(opc::LWR, 3, 1, static_cast<s32>(b)), kBreak});
        c.run();
        CHECK(c.r(2) == kLwlExpect[b]);
        CHECK(c.r(3) == kLwrExpect[b]);
    }
    // LWR that does not load the whole word keeps bits 63..32 of rt instead of sign-extending
    // (real hardware, ps2autotests cpu/ee/lsu.expected L79: rt 00001338_00001337, `lwr +1` of
    // the word 0x23456789 -> 00001338 00234567); b = 0 sign-extends (L77 -> 00000000 23456789).
    const u64 kLwrKeepUpper[4] = {0x0000000044332211ull, 0x0000133800443322ull,
                                  0x0000133800004433ull, 0x0000133800001344ull};
    for (u32 b = 0; b < 4; ++b) {
        CAPTURE(b);
        Cpu c;
        mem_write64(c.ctx, kData, 0x8877665544332211ull);
        c.set(1, kData);
        c.set(3, 0x0000133800001337ull);
        c.set_hi(3, 0x0000133A00001339ull);
        c.load({M(opc::LWR, 3, 1, static_cast<s32>(b)), kBreak});
        c.run();
        CHECK(c.r(3) == kLwrKeepUpper[b]);
        CHECK(c.rhi(3) == 0x0000133A00001339ull);  // bits 127..64 untouched
    }
    // The hardware row itself: C_PATTERN[1][0] = 0x23456789 at kData.
    {
        Cpu c;
        mem_write32(c.ctx, kData, 0x23456789u);
        c.set(1, kData);
        c.set(3, 0x0000133800001337ull);
        c.set(4, 0x0000133800001337ull);
        c.load({M(opc::LWR, 3, 1, 1), M(opc::LWR, 4, 1, 0), kBreak});
        c.run();
        CHECK(c.r(3) == 0x0000133800234567ull);  // L79
        CHECK(c.r(4) == 0x0000000023456789ull);  // L77
    }
    // The idiom: lwl rt,3+off(base); lwr rt,off(base) loads the unaligned word at off.
    Cpu c;
    mem_write64(c.ctx, kData, 0x8877665544332211ull);
    c.set(1, kData);
    c.load({M(opc::LWL, 4, 1, 4), M(opc::LWR, 4, 1, 1), M(opc::LWL, 5, 1, 6), M(opc::LWR, 5, 1, 3), kBreak});
    c.run();
    CHECK(c.r(4) == 0x0000000055443322ull);
    CHECK(c.r(5) == 0x0000000077665544ull);
}

TEST_CASE("interp: swl/swr on all four alignments (little-endian merge)") {
    const u32 kSwlExpect[4] = {0x443322AAu, 0x4433AABBu, 0x44AABBCCu, 0xAABBCCDDu};
    const u32 kSwrExpect[4] = {0xAABBCCDDu, 0xBBCCDD11u, 0xCCDD2211u, 0xDD332211u};
    for (u32 b = 0; b < 4; ++b) {
        CAPTURE(b);
        Cpu c;
        mem_write32(c.ctx, kData, 0x44332211u);
        mem_write32(c.ctx, kData + 0x10, 0x44332211u);
        c.set(1, kData);
        c.set(2, 0xFFFFFFFFAABBCCDDull);
        c.load({M(opc::SWL, 2, 1, static_cast<s32>(b)), M(opc::SWR, 2, 1, static_cast<s32>(0x10 + b)), kBreak});
        c.run();
        CHECK(mem_read32(c.ctx, kData) == kSwlExpect[b]);
        CHECK(mem_read32(c.ctx, kData + 0x10) == kSwrExpect[b]);
        CHECK(mem_read32(c.ctx, kData + 4) == 0);         // neighbours untouched
        CHECK(mem_read32(c.ctx, kData + 0x14) == 0);
    }
    // The idiom: swl rt,3+off(base); swr rt,off(base) stores the unaligned word at off.
    Cpu c;
    c.set(1, kData);
    c.set(2, 0xAABBCCDDu);
    c.load({M(opc::SWL, 2, 1, 4), M(opc::SWR, 2, 1, 1), kBreak});
    c.run();
    CHECK(mem_read64(c.ctx, kData) == 0x000000AABBCCDD00ull);
}

TEST_CASE("interp: ldl/ldr on all eight alignments") {
    // Memory bytes at kData: 01 02 .. 08 -> aligned doubleword 0x0807060504030201.
    const u64 kLdlExpect[8] = {0x01AAAAAAAAAAAAAAull, 0x0201AAAAAAAAAAAAull, 0x030201AAAAAAAAAAull,
                               0x04030201AAAAAAAAull, 0x0504030201AAAAAAull, 0x060504030201AAAAull,
                               0x07060504030201AAull, 0x0807060504030201ull};
    const u64 kLdrExpect[8] = {0x0807060504030201ull, 0xAA08070605040302ull, 0xAAAA080706050403ull,
                               0xAAAAAA0807060504ull, 0xAAAAAAAA08070605ull, 0xAAAAAAAAAA080706ull,
                               0xAAAAAAAAAAAA0807ull, 0xAAAAAAAAAAAAAA08ull};
    for (u32 b = 0; b < 8; ++b) {
        CAPTURE(b);
        Cpu c;
        mem_write64(c.ctx, kData, 0x0807060504030201ull);
        mem_write64(c.ctx, kData + 8, 0x100F0E0D0C0B0A09ull);
        c.set(1, kData);
        c.set(2, 0xAAAAAAAAAAAAAAAAull);
        c.set(3, 0xAAAAAAAAAAAAAAAAull);
        c.load({M(opc::LDL, 2, 1, static_cast<s32>(b)), M(opc::LDR, 3, 1, static_cast<s32>(b)), kBreak});
        c.run();
        CHECK(c.r(2) == kLdlExpect[b]);
        CHECK(c.r(3) == kLdrExpect[b]);
    }
    // The idiom: ldl rt,7+off(base); ldr rt,off(base) loads the unaligned doubleword at off.
    Cpu c;
    mem_write64(c.ctx, kData, 0x0807060504030201ull);
    mem_write64(c.ctx, kData + 8, 0x100F0E0D0C0B0A09ull);
    c.set(1, kData);
    c.load({M(opc::LDL, 4, 1, 10), M(opc::LDR, 4, 1, 3), kBreak});
    c.run();
    CHECK(c.r(4) == 0x0B0A090807060504ull);
}

TEST_CASE("interp: sdl/sdr on all eight alignments") {
    const u64 kSdlExpect[8] = {0x08070605040302F1ull, 0x080706050403F1F2ull, 0x0807060504F1F2F3ull,
                               0x08070605F1F2F3F4ull, 0x080706F1F2F3F4F5ull, 0x0807F1F2F3F4F5F6ull,
                               0x08F1F2F3F4F5F6F7ull, 0xF1F2F3F4F5F6F7F8ull};
    const u64 kSdrExpect[8] = {0xF1F2F3F4F5F6F7F8ull, 0xF2F3F4F5F6F7F801ull, 0xF3F4F5F6F7F80201ull,
                               0xF4F5F6F7F8030201ull, 0xF5F6F7F804030201ull, 0xF6F7F80504030201ull,
                               0xF7F8060504030201ull, 0xF807060504030201ull};
    for (u32 b = 0; b < 8; ++b) {
        CAPTURE(b);
        Cpu c;
        mem_write64(c.ctx, kData, 0x0807060504030201ull);
        mem_write64(c.ctx, kData + 0x10, 0x0807060504030201ull);
        c.set(1, kData);
        c.set(2, 0xF1F2F3F4F5F6F7F8ull);
        c.load({M(opc::SDL, 2, 1, static_cast<s32>(b)), M(opc::SDR, 2, 1, static_cast<s32>(0x10 + b)), kBreak});
        c.run();
        CHECK(mem_read64(c.ctx, kData) == kSdlExpect[b]);
        CHECK(mem_read64(c.ctx, kData + 0x10) == kSdrExpect[b]);
        CHECK(mem_read64(c.ctx, kData + 8) == 0);
        CHECK(mem_read64(c.ctx, kData + 0x18) == 0);
    }
    // The idiom: sdl rt,7+off(base); sdr rt,off(base) stores the unaligned doubleword at off.
    Cpu c;
    c.set(1, kData);
    c.set(2, 0xF1F2F3F4F5F6F7F8ull);
    c.load({M(opc::SDL, 2, 1, 10), M(opc::SDR, 2, 1, 3), kBreak});
    c.run();
    CHECK(mem_read64(c.ctx, kData) == 0xF4F5F6F7F8000000ull);      // F8 lands at kData+3
    CHECK(mem_read64(c.ctx, kData + 8) == 0x0000000000F1F2F3ull);  // F1 lands at kData+10
}

// ============================================================================ control flow

TEST_CASE("interp: branch executes its delay slot, then transfers; not-taken falls through") {
    Cpu c;
    c.load({
        LI(1, 1),               // +0
        B(opc::BEQ, 0, 0, 2),   // +4  taken -> +16
        LI(2, 2),               // +8  delay slot: executes
        LI(3, 3),               // +12 skipped
        B(opc::BNE, 0, 0, 2),   // +16 not taken
        LI(4, 4),               // +20 delay slot: executes
        LI(5, 5),               // +24 falls through here
        kBreak,                 // +28
    });
    const u64 steps = c.run();
    CHECK(c.r(1) == 1);
    CHECK(c.r(2) == 2);
    CHECK(c.r(3) == 0);
    CHECK(c.r(4) == 4);
    CHECK(c.r(5) == 5);
    CHECK(steps == 5);          // li, beq+slot, bne+slot, li, break
    CHECK(c.ctx->cycles == 7);  // every executed instruction costs 1
    check_ended_at(c, kBase + 28);
}

TEST_CASE("interp: branch operands and jr target are read before the delay slot runs") {
    Cpu c;
    c.set(1, 0);
    c.set(2, kBase + 0x20);
    c.load({
        B(opc::BEQ, 1, 0, 2),   // +0  $1 == 0 -> taken to +12
        LI(1, 1),               // +4  slot changes $1: too late for the branch
        LI(9, 9),               // +8  skipped
        R(sp::JR, 0, 2, 0),     // +12 jr $2 -> +0x20
        LI(2, 7),               // +16 slot clobbers $2: target already latched
        kBreak,                 // +20 (not reached)
    });
    c.load({kBreak}, kBase + 0x20);
    c.run();
    CHECK(c.r(1) == 1);
    CHECK(c.r(9) == 0);
    CHECK(c.r(2) == 7);
    check_ended_at(c, kBase + 0x20);
}

TEST_CASE("interp: branch-likely runs the slot when taken and annuls it when not") {
    Cpu c;
    c.load({
        B(opc::BNEL, 0, 0, 2),  // +0  not taken -> slot annulled, pc += 8
        LI(1, 1),               // +4  annulled
        LI(2, 2),               // +8
        B(opc::BEQL, 0, 0, 2),  // +12 taken -> +24, slot runs
        LI(3, 3),               // +16 slot
        LI(4, 4),               // +20 skipped
        RI(ri::BGEZL, 0, 2),    // +24 $0 >= 0: taken -> +36
        LI(5, 5),               // +28 slot
        LI(6, 6),               // +32 skipped
        RI(ri::BLTZL, 0, 2),    // +36 $0 < 0 false -> annul
        LI(7, 7),               // +40 annulled
        B(opc::BLEZL, 0, 0, 1), // +44 $0 <= 0: taken -> +52
        LI(8, 8),               // +48 slot
        kBreak,                 // +52
    });
    const u64 steps = c.run();
    CHECK(c.r(1) == 0);
    CHECK(c.r(2) == 2);
    CHECK(c.r(3) == 3);
    CHECK(c.r(4) == 0);
    CHECK(c.r(5) == 5);
    CHECK(c.r(6) == 0);
    CHECK(c.r(7) == 0);
    CHECK(c.r(8) == 8);
    CHECK(steps == 7);
    CHECK(c.ctx->cycles == 10);  // annulled slots cost nothing: bnel, li, beql+li, bgezl+li, bltzl, blezl+li, break
    check_ended_at(c, kBase + 52);
}

TEST_CASE("interp: j/jal/jalr/jr link values and targets") {
    Cpu c;
    c.set(6, kBase + 0x30);
    c.set(7, kBase + 0x50);
    c.load({
        JAL(kBase + 0x20),      // +0   $31 = +8
        LI(1, 1),               // +4   slot
        kBreak,                 // +8   final stop (jr $31 returns here)
        kNop,                   // +12
        kNop,                   // +16
        kNop,                   // +20
        kNop,                   // +24
        kNop,                   // +28
    });
    c.load({
        R(sp::JALR, 5, 6, 0),   // +0x20 jalr $5,$6 -> +0x30, $5 = +0x28
        LI(2, 2),               // +0x24 slot
        LI(9, 9),               // +0x28 skipped
        kNop,                   // +0x2C
        R(sp::JALR, 7, 7, 0),   // +0x30 jalr $7,$7 (rd == rs) -> +0x50, $7 = +0x38
        LI(3, 3),               // +0x34 slot
    }, kBase + 0x20);
    c.load({
        J(kBase + 0x60),        // +0x50
        LI(4, 4),               // +0x54 slot
        LI(9, 9),               // +0x58 skipped
    }, kBase + 0x50);
    c.load({
        R(sp::JR, 0, 31, 0),    // +0x60 jr $31 -> +8
        LI(8, 8),               // +0x64 slot
    }, kBase + 0x60);
    c.run();
    CHECK(c.r(31) == kBase + 8);
    CHECK(c.r(5) == kBase + 0x28);
    CHECK(c.r(7) == kBase + 0x38);
    CHECK(c.r(1) == 1);
    CHECK(c.r(2) == 2);
    CHECK(c.r(3) == 3);
    CHECK(c.r(4) == 4);
    CHECK(c.r(8) == 8);
    CHECK(c.r(9) == 0);
    check_ended_at(c, kBase + 8);
}

TEST_CASE("interp: bltzal/bgezal(l) write the link even when not taken; bltz/bgez/bgtz") {
    Cpu c;
    c.set(1, 1);
    c.set(2, 0xFFFFFFFFFFFFFFFFull);  // -1
    c.load({
        RI(ri::BLTZAL, 1, 1),    // +0  1 < 0 false: not taken, $31 = +8
        kNop,                    // +4  slot
        R(sp::OR, 10, 31, 0),    // +8  $10 = link of the not-taken bltzal
        RI(ri::BGEZAL, 1, 2),    // +12 taken -> +24, $31 = +20
        kNop,                    // +16 slot
        LI(9, 9),                // +20 skipped
        R(sp::OR, 11, 31, 0),    // +24 $11 = +20
        RI(ri::BLTZALL, 1, 1),   // +28 not taken: slot annulled, $31 = +36
        LI(9, 9),                // +32 annulled
        R(sp::OR, 12, 31, 0),    // +36 $12 = +36
        RI(ri::BGEZALL, 2, 1),   // +40 -1 >= 0 false: annulled, $31 = +48
        LI(9, 9),                // +44 annulled
        R(sp::OR, 13, 31, 0),    // +48 $13 = +48
        RI(ri::BLTZ, 2, 2),      // +52 -1 < 0: taken -> +64
        LI(3, 3),                // +56 slot
        LI(9, 9),                // +60 skipped
        B(opc::BGTZ, 2, 0, 1),   // +64 -1 > 0 false
        kNop,                    // +68
        B(opc::BGTZ, 1, 0, 2),   // +72 1 > 0: taken -> +84
        LI(4, 4),                // +76 slot
        LI(9, 9),                // +80 skipped
        RI(ri::BGEZ, 0, 2),      // +84 0 >= 0: taken -> +96
        LI(5, 5),                // +88 slot
        LI(9, 9),                // +92 skipped
        kBreak,                  // +96
    });
    c.run();
    CHECK(c.r(10) == kBase + 8);
    CHECK(c.r(11) == kBase + 20);
    CHECK(c.r(12) == kBase + 36);
    CHECK(c.r(13) == kBase + 48);
    CHECK(c.r(3) == 3);
    CHECK(c.r(4) == 4);
    CHECK(c.r(5) == 5);
    CHECK(c.r(9) == 0);
    check_ended_at(c, kBase + 96);
}

TEST_CASE("interp: a counted loop accounts every executed instruction in ctx->cycles") {
    Cpu c;
    c.load({
        LI(1, 10),               // +0
        I(opc::ADDIU, 1, 1, -1), // +4  loop:
        B(opc::BNE, 1, 0, -2),   // +8  -> +4 while $1 != 0
        R(sp::ADDU, 2, 2, 1),    // +12 slot: $2 += $1 (runs 10 times: 9+8+...+0 = 45)
        kBreak,                  // +16
    });
    const u64 steps = c.run();
    CHECK(c.r(1) == 0);
    CHECK(c.r(2) == 45);
    CHECK(steps == 1 + 10 * 2 + 1);
    CHECK(c.ctx->cycles == 1 + 10 * 3 + 1);
    check_ended_at(c, kBase + 16);
}

TEST_CASE("interp: a store to the debug exit port in a delay slot stops the guest") {
    Cpu c;
    c.set(4, 0x1000FFF0u);
    c.set(5, 42);
    c.load({
        B(opc::BEQ, 0, 0, -1),  // +0 b . (self loop)
        M(opc::SW, 5, 4, 0),    // +4 slot: sw $5,0($4) -> exit 42
        kBreak,                 // +8 never reached
    });
    const u64 steps = c.run();
    CHECK(steps == 1);
    CHECK(c.ctx->exited);
    CHECK(c.ctx->exit_code == 42);
    CHECK(c.ctx->pc == kBase);  // the branch was taken
    // Once exited, stepping is a no-op.
    ps2::interp_step(c.ctx);
    CHECK(c.ctx->pc == kBase);
    CHECK(c.ctx->cycles == 2);
}

// ================================================================= branch in a delay slot
// Hardware rows (ps2autotests cpu/ee/branchdelay and cpu/ee_fpu/branchdelay, real-hardware
// .expected; rule in interp.cpp above step()). The program mirrors the drivers: a prefix that
// makes every branch taken, four branches each in the previous one's slot, a nop, then four
// targets. Target N is `li $2, N` (the driver's result), `ori $10, $10, 1 << N` (which targets
// ran past their first instruction), `j skip`, nop.
namespace {
namespace c1 = ps2::ee::opc::cop1;
constexpr u32 kCeqS00 = mk_rtype(opc::COP1, c1::S, 0, 0, 0, c1::s::C_EQ);  // c.eq.s $f0, $f0
static_assert(kCeqS00 == 0x46000032u);
constexpr u32 BC1(u32 cond, s32 off) { return mk_itype(opc::COP1, c1::BC1, cond, off); }
static_assert(BC1(c1::BC1TL, 1) == 0x45030001u);

constexpr u32 kT1 = kBase + 24, kT2 = kBase + 40, kT3 = kBase + 56, kT4 = kBase + 72, kSkip = kBase + 88;

/// `br(off)` encodes one branch with a word offset from its delay slot.
template <class Br>
void load_delay_branch_program(Cpu& c, u32 prefix, Br br) {
    c.set(2, 0xFFFFFFFFFFFFFFFFull);  // result = -1, as in the drivers
    c.load({
        prefix,     // +0
        br(4),      // +4  O  -> t1 (+24)
        br(7),      // +8  S1 -> t2 (+40)
        br(10),     // +12 S2 -> t3 (+56)
        br(13),     // +16 S3 -> t4 (+72)
        kNop,       // +20
    });
    const u32 targets[] = {kT1, kT2, kT3, kT4};
    for (u32 n = 1; n <= 4; ++n) {
        c.load({LI(2, s32(n)), I(opc::ORI, 10, 10, s32(1u << n)), J(kSkip), kNop}, targets[n - 1]);
    }
    c.load({kBreak}, kSkip);
}
}  // namespace

TEST_CASE("interp: branch in a delay slot, hardware row 1 (beq x4): chain, result 2") {
    Cpu c;
    load_delay_branch_program(c, LI(8, 0), [](s32 off) { return B(opc::BEQ, 8, 8, off); });
    const u64 steps = c.run();
    CHECK(c.r(2) == 2);        // beq: delay branch: 00000002
    CHECK(c.r(10) == 0x4u);    // only target2 ran past its first instruction
    // li; {O, S1, t1's li as S1's slot}; t2's li; ori; {j, nop}; break
    CHECK(steps == 6);
    CHECK(c.ctx->cycles == 9);
    check_ended_at(c, kSkip);
}

TEST_CASE("interp: branch in a delay slot, hardware row 2 (bc1t x4): each slot branch overrides, result 4") {
    Cpu c;
    load_delay_branch_program(c, kCeqS00, [](s32 off) { return BC1(c1::BC1T, off); });
    const u64 steps = c.run();
    CHECK(c.r(2) == 4);        // bc1t: delay branch: 00000004
    CHECK(c.r(10) == 0x10u);   // straight to target4
    // c.eq.s; {O, S1, S2, S3, nop}; li; ori; {j, nop}; break
    CHECK(steps == 6);
    CHECK(c.ctx->cycles == 11);
    check_ended_at(c, kSkip);
}

TEST_CASE("interp: branch in a delay slot, hardware row 3 (bc1tl x4): chain, result 2") {
    Cpu c;
    load_delay_branch_program(c, kCeqS00, [](s32 off) { return BC1(c1::BC1TL, off); });
    const u64 steps = c.run();
    CHECK(c.r(2) == 2);        // bc1tl: delay branch: 00000002
    CHECK(c.r(10) == 0x4u);
    CHECK(steps == 6);
    CHECK(c.ctx->cycles == 9);
    check_ended_at(c, kSkip);
}

TEST_CASE("interp: branch in a delay slot, unrecorded cases follow the documented assumptions") {
    SUBCASE("a not-taken slot branch has no effect: the outer transfer stands") {
        Cpu c;
        load_delay_branch_program(c, LI(8, 0), [](s32 off) { return B(opc::BEQ, 8, 8, off); });
        c.load({B(opc::BNE, 8, 8, 7)}, kBase + 8);  // S1: bne $t0,$t0 (never taken)
        c.run();
        CHECK(c.r(2) == 1);
        CHECK(c.r(10) == 0x2u);
        check_ended_at(c, kSkip);
    }
    SUBCASE("a not-taken likely slot branch annuls its own slot: the outer target's first instruction") {
        Cpu c;
        load_delay_branch_program(c, LI(8, 0), [](s32 off) { return B(opc::BEQ, 8, 8, off); });
        c.load({B(opc::BNEL, 8, 8, 7)}, kBase + 8);  // S1: bnel $t0,$t0 (never taken)
        c.run();
        CHECK(c.r(2) == 0xFFFFFFFFFFFFFFFFull);  // t1's li annulled
        CHECK(c.r(10) == 0x2u);                  // t1 continues at its second instruction
        check_ended_at(c, kSkip);
    }
    SUBCASE("jal in a delay slot links to its own pc + 8") {
        Cpu c;
        c.load({
            B(opc::BEQ, 0, 0, 3),   // +0  -> +16
            JAL(kBase + 0x20),      // +4  slot: jal +0x20, $31 = +12; its slot is +16 (chain)
            kBreak,                 // +8
            kBreak,                 // +12
            LI(3, 3),               // +16 runs as the jal's slot
            kBreak,                 // +20 skipped
        });
        c.load({kBreak}, kBase + 0x20);
        c.run();
        CHECK(c.r(31) == kBase + 12);
        CHECK(c.r(3) == 3);
        check_ended_at(c, kBase + 0x20);
    }
    SUBCASE("a chain that never reaches a plain instruction is stopped, not spun on forever") {
        Cpu c;
        c.load({
            B(opc::BEQ, 0, 0, -1),  // +0 -> +0
            B(opc::BEQ, 0, 0, -2),  // +4 -> +0, in +0's slot; +0 then runs as its slot, ...
        });
        const u64 steps = c.run(10);
        CHECK(steps == 1);
        CHECK(c.ctx->exited);
        CHECK(c.ctx->exit_code == 253);
    }
}

// ============================================================================ exits / traps

TEST_CASE("interp: syscall/break/trap/unimplemented/invalid exit codes and pc") {
    namespace c0 = ps2::ee::opc::cop0;
    namespace c2 = ps2::ee::opc::cop2;
    namespace mm = ps2::ee::opc::mmi;
    // `code` is the exit code after running {word, BREAK}: 251 means `word` did NOT stop the
    // guest and the terminating BREAK did; anything else means `word` itself stopped it.
    struct Case {
        const char* name;
        u32 word;
        int code;
        bool stops;
        u32 stop_pc = kBase + 4;  // pc after a stop: past the instruction, unless it is a branch
    };
    const Case cases[] = {
        {"syscall", mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::SYSCALL), 250, true},
        {"break", kBreak, 251, true},
        {"teq $1,$1", R(sp::TEQ, 0, 1, 1), 252, true},
        {"tge $1,$2 (1 >= 0)", R(sp::TGE, 0, 1, 2), 252, true},
        {"tgeu $2,$1 (0 >=u 1) no trap", R(sp::TGEU, 0, 2, 1), 251, false},
        {"tlt $2,$1 (0 < 1)", R(sp::TLT, 0, 2, 1), 252, true},
        {"tltu $3,$1 (-1 <u 1) no trap", R(sp::TLTU, 0, 3, 1), 251, false},
        {"tne $1,$1 no trap", R(sp::TNE, 0, 1, 1), 251, false},
        {"tnei $1,1 no trap", RI(ri::TNEI, 1, 1), 251, false},
        {"tnei $1,2", RI(ri::TNEI, 1, 2), 252, true},
        {"teqi $3,-1", RI(ri::TEQI, 3, -1), 252, true},
        {"tgei $3,0 (-1 >= 0) no trap", RI(ri::TGEI, 3, 0), 251, false},
        {"tgeiu $3,0 (0xFF..FF >=u 0)", RI(ri::TGEIU, 3, 0), 252, true},
        {"tlti $3,0 (-1 < 0)", RI(ri::TLTI, 3, 0), 252, true},
        {"tltiu $1,-1 (1 <u 0xFF..FF)", RI(ri::TLTIU, 1, -1), 252, true},
        // COP2 macro mode is implemented (M1.7): these execute; only the VU0 micro-program
        // starts (M5) stop the guest. (BC2x: vu0_macro_test.cpp, it needs a delay slot.)
        {"vsub (COP2 macro) executes", mk_rtype(opc::COP2, c2::SPECIAL_MIN | 0xF, 2, 1, 3, c2::s1::VSUB), 251, false},
        {"lqc2 (COP2) executes", M(opc::LQC2, 1, 1, 0), 251, false},
        {"qmfc2 (COP2) executes", mk_rtype(opc::COP2, c2::QMFC2, 1, 2, 0, 0), 251, false},
        {"vcallms (VU0 micro start, M5)", mk_rtype(opc::COP2, c2::SPECIAL_MIN, 0, 8, 0, c2::s1::VCALLMS), 253, true},
        // MMI is implemented (M1.4): these execute and the terminating BREAK stops the guest.
        {"paddw (MMI0) executes", MMI(mm::MMI0, 3, 1, 2, mm::mmi0::PADDW), 251, false},
        {"plzcw (MMI) executes", MMI(mm::PLZCW, 3, 1, 0), 251, false},
        {"pmfhl.lw (MMI) executes", MMI(mm::PMFHL, 3, 0, 0, mm::pmfhl::LW), 251, false},
        {"psllh (MMI) executes", MMI(mm::PSLLH, 3, 0, 1, 4), 251, false},
        // BC0x test CPCOND0 since M2.3 (dmac_test.cpp): with D_PCR = 0 it is 1, so bc0f falls
        // through and bc0tl is taken; either way the BREAK in the delay slot runs inside the
        // branch's unit and stops the guest there (one step, pc after the unit).
        {"bc0f (COP0 branch, CPCOND0 = 1: slot BREAK)", mk_itype(opc::COP0, c0::BC0, c0::BC0F, 1), 251, true, kBase + 8},
        {"bc0tl (COP0 branch-likely, taken: slot BREAK)", mk_itype(opc::COP0, c0::BC0, c0::BC0TL, 1), 251, true, kBase + 8},
        {"vcallmsr (VU0 micro start, M5)", mk_rtype(opc::COP2, c2::SPECIAL_MIN, 0, 27, 0, c2::s1::VCALLMSR), 253, true},
        {"invalid (COP3 opcode 0x13)", 0x4C000000u, 255, true},
        {"invalid (dmult, SPECIAL 0x1C)", R(0x1C, 0, 1, 2), 255, true},
        {"invalid (ll, opcode 0x30)", 0xC0000000u, 255, true},
    };
    for (const Case& k : cases) {
        INFO("case: ", k.name);
        Cpu c;
        c.set(1, 1);
        c.set(2, 0);
        c.set(3, 0xFFFFFFFFFFFFFFFFull);
        c.set(4, 0x1000FFF0u);
        c.load({k.word, kBreak});
        const u64 steps = c.run();
        CHECK(c.ctx->exited);
        CHECK(c.ctx->exit_code == k.code);
        if (k.stops) {
            CHECK(steps == 1);
            CHECK(c.ctx->pc == k.stop_pc);
        } else {
            CHECK(steps == 2);  // the instruction did not trap; the terminating BREAK stopped us
            CHECK(c.ctx->pc == kBase + 8);
        }
    }
}

TEST_CASE("interp: syscall leaves $v1 and its operands alone and reports the number") {
    Cpu c;
    c.set(3, 0x7D);  // $v1 = syscall number (ps2sdk convention); 0x7D is not modelled by the kernel HLE
    c.set(4, 0x1234);
    c.load({LI(3, 0x7D), mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::SYSCALL), kBreak});
    c.run();
    CHECK(c.ctx->exit_code == 250);
    CHECK(c.r(3) == 0x7D);
    CHECK(c.r(4) == 0x1234);
    CHECK(c.ctx->pc == kBase + 8);
}

TEST_CASE("interp: a syscall the kernel HLE handles sets $v0 and continues at pc + 4") {
    ps2::kernel_reset();
    Cpu c;
    c.set(2, 0xDEAD);
    // GetMemorySize (0x7F), then BREAK: the BREAK after the syscall is what stops the run.
    c.load({LI(3, 0x7F), mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::SYSCALL), kBreak});
    c.run();
    CHECK(c.ctx->exit_code == 251);
    CHECK(c.r(2) == 32u * 1024 * 1024);
    CHECK(c.r(3) == 0x7F);
    CHECK(c.ctx->pc == kBase + 12);
    ps2::kernel_reset();
}

// ================================================================================== COP0

TEST_CASE("interp: mfc0/mtc0 on status/cause/epc/count, ei/di toggle EIE, eret returns to epc") {
    namespace c0 = ps2::ee::opc::cop0;
    constexpr u32 kEi = mk_rtype(opc::COP0, c0::CO, 0, 0, 0, c0::co::EI);
    constexpr u32 kDi = mk_rtype(opc::COP0, c0::CO, 0, 0, 0, c0::co::DI);
    constexpr u32 kEret = mk_rtype(opc::COP0, c0::CO, 0, 0, 0, c0::co::ERET);
    static_assert(kEi == 0x42000038u);
    static_assert(kEret == 0x42000018u);
    Cpu c;
    c.set(1, 0x80000002u);  // status with EXL set (and a high bit, to check sign extension)
    c.set(2, 0xCAFE0000u);
    c.set(3, 77);
    c.set(4, kBase + 0x40);
    c.load({
        mk_rtype(opc::COP0, c0::MTC0, 1, 12, 0, 0),  // mtc0 $1, $12 (Status)
        mk_rtype(opc::COP0, c0::MTC0, 2, 13, 0, 0),  // mtc0 $2, $13 (Cause)
        mk_rtype(opc::COP0, c0::MTC0, 3, 9, 0, 0),   // mtc0 $3, $9  (Count)
        mk_rtype(opc::COP0, c0::MTC0, 4, 14, 0, 0),  // mtc0 $4, $14 (EPC)
        mk_rtype(opc::COP0, c0::MTC0, 3, 16, 0, 0),  // mtc0 $3, $16 (Config: stored, M1.6)
        mk_rtype(opc::COP0, c0::MFC0, 10, 12, 0, 0), // mfc0 $10, $12 -> sign-extended
        mk_rtype(opc::COP0, c0::MFC0, 11, 13, 0, 0),
        mk_rtype(opc::COP0, c0::MFC0, 12, 9, 0, 0),
        mk_rtype(opc::COP0, c0::MFC0, 13, 14, 0, 0),
        mk_rtype(opc::COP0, c0::MFC0, 14, 16, 0, 0), // Config reads back
        kEi,
        mk_rtype(opc::COP0, c0::MFC0, 15, 12, 0, 0), // EIE set
        kDi,
        mk_rtype(opc::COP0, c0::MFC0, 16, 12, 0, 0), // EIE clear again
        kEi,
        kEret,                                       // +0x3C -> epc (+0x40), EXL cleared; no delay slot
    });
    c.load({
        mk_rtype(opc::COP0, c0::MFC0, 17, 12, 0, 0), // +0x40
        kBreak,                                      // +0x44
    }, kBase + 0x40);
    c.run();
    CHECK(c.r(10) == 0xFFFFFFFF80000002ull);
    CHECK(c.r(11) == 0xFFFFFFFFCAFE0000ull);
    // Count increments every EE cycle (ps2tek "Count"): written 77, read five 1-cycle COP0
    // instructions later (mtc0 EPC, mtc0 Config, mfc0 Status, mfc0 Cause, the mfc0 Count itself).
    CHECK(c.r(12) == 77 + 5);
    CHECK(c.r(13) == kBase + 0x40);
    CHECK(c.r(14) == 77);  // Config is plain storage (M1.6)
    CHECK(c.r(15) == 0xFFFFFFFF80010002ull);
    CHECK(c.r(16) == 0xFFFFFFFF80000002ull);
    CHECK(c.r(17) == 0xFFFFFFFF80010000ull);  // EIE still set, EXL cleared by eret
    CHECK(c.ctx->cop0_status == 0x80010000u);
    CHECK(c.ctx->cop0_epc == kBase + 0x40);
    check_ended_at(c, kBase + 0x44);
}

// ============================================================================ run modes

TEST_CASE("interp: interp_run_until_known stops at a table entry only when translating") {
    const EntryTable empty{nullptr, 0};
    // lookup() returns the fn pointer, so the entry needs a real (never called) function.
    const Entry real[] = {{kBase + 8, [](Ctx*) {}}};
    const EntryTable real_table{real, 1};

    Cpu c;
    c.load({LI(1, 1), LI(2, 2), LI(3, 3), kBreak});
    ps2::interp_run_until_known(c.ctx, real_table, true);
    CHECK_FALSE(c.ctx->exited);
    CHECK(c.ctx->pc == kBase + 8);
    CHECK(c.r(1) == 1);
    CHECK(c.r(2) == 2);
    CHECK(c.r(3) == 0);
    CHECK(c.ctx->cycles == 2);

    // Called at a pc that IS in the table: returns immediately, executes nothing.
    ps2::interp_run_until_known(c.ctx, real_table, true);
    CHECK(c.ctx->pc == kBase + 8);
    CHECK(c.r(3) == 0);

    // translate = false ignores the table and runs to exit.
    ps2::interp_run_until_known(c.ctx, real_table, false);
    CHECK(c.ctx->exited);
    CHECK(c.ctx->exit_code == 251);
    CHECK(c.r(3) == 3);
    check_ended_at(c, kBase + 12);

    Cpu d;
    d.load({LI(1, 1), LI(2, 2), LI(3, 3), kBreak});
    ps2::interp_run_until_known(d.ctx, empty, true);
    CHECK(d.ctx->exited);
    CHECK(d.r(3) == 3);
}

TEST_CASE("interp: instruction fetch outside RAM/scratchpad or misaligned is a fetch fault") {
    Cpu c;
    c.ctx->pc = 0x02000000u;  // first byte past the 32 MB of RAM
    ps2::interp_step(c.ctx);
    CHECK(c.ctx->exited);
    CHECK(c.ctx->exit_code == 254);
    CHECK(c.ctx->cycles == 0);

    Cpu d;
    d.ctx->pc = kBase + 2;
    d.run();
    CHECK(d.ctx->exited);
    CHECK(d.ctx->exit_code == 254);

    // Code in the scratchpad runs.
    Cpu e;
    e.ctx->pc = 0x70000100u;
    e.load({LI(1, 5), kBreak}, 0x70000100u);
    e.run();
    CHECK(e.r(1) == 5);
    check_ended_at(e, 0x70000104u);

    // Code through the KSEG0 alias of RAM runs (pc keeps the alias bits).
    Cpu f;
    f.ctx->pc = 0x80100000u;
    f.load({LI(1, 6), kBreak});
    f.run();
    CHECK(f.r(1) == 6);
    check_ended_at(f, 0x80100004u);
}

TEST_CASE("interp: sync/pref/cache are nops that still cost a cycle") {
    Cpu c;
    c.set(1, kData);
    c.load({
        mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::SYNC),
        M(opc::PREF, 0, 1, 0),
        M(opc::CACHE, 0x14, 1, 0),  // cache op 0x14 (DHIN-style hint) : ignored
        kBreak,
    });
    const u64 steps = c.run();
    CHECK(steps == 4);
    CHECK(c.ctx->cycles == 4);
    CHECK(c.r(1) == kData);
    check_ended_at(c, kBase + 12);
}
