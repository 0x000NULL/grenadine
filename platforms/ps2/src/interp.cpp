// Fallback R5900 integer interpreter (STATUS.md task 9). Table-driven from the shared X-macro
// inventory: decode() gives Op/Group/fields, this file gives semantics. It is the oracle for
// differential testing of the translator, so it favours obvious over fast.
//
// Register-write rules (public MIPS III/R5900 knowledge; ps2tek "EE Registers": the GPRs are
// 128-bit but "the full 128 bits are only used in certain instructions"):
//   * 32-bit results (ADD/ADDU/ADDI*/SUB*/SLL/SRL/SRA/*V, LUI, MULT/DIV results, LW/LWL/LWR,
//     MFC0, MFSA) are sign-extended from bit 31 into the low 64 bits (gpr.d[0]).
//   * 64-bit results (DADD family, logic ops, SLT family, DSLL family, LD/LDL/LDR, MOVZ/MOVN,
//     MFHI/MFLO, link registers) write gpr.d[0].
//   * Neither touches the upper 64 bits (gpr.d[1]); only LQ and the MMI/128-bit ops write both
//     halves. tests/unit/interp_test.cpp pins this down.
//   * gpr[0] is never written: every writer goes through set32/set64/set128 which skip $zero.
//   * ADD/ADDI/SUB/DADD/DADDI/DSUB do not raise the integer-overflow exception here. The R5900
//     does implement it, but no compiler emits the trapping forms for real code and the M0
//     runtime has no exception model, so they behave as their unsigned twins. (M1 conformance
//     may revisit; noted in the task report.)
//   * MULT/MULTU/MADD/MADDU and their pipeline-1 twins also copy LO into rd when rd != 0 (R5900
//     extension). DIV family results are sign-extended 32 -> 64 into lo/hi; pipeline 1 uses
//     d[1] of hi/lo (Ctx layout).
//   * DIV by zero follows the usual MIPS-emulation convention: quotient = -1 if the dividend is
//     >= 0 else +1, remainder = dividend. DIVU by zero: quotient = 0xFFFFFFFF, remainder =
//     dividend. INT_MIN / -1: quotient = INT_MIN, remainder 0. Hardware leaves these UNPREDICTABLE,
//     so nothing correct depends on them; the convention just keeps the oracle deterministic.
//
// Control flow: a branch/jump and its delay slot execute as one unit (interp_step). The branch
// reads its operands and writes its link register BEFORE the slot runs, as the pipeline does.
// A not-taken branch-likely annuls the slot (pc += 8, no cycles for the slot). A branch inside
// a delay slot is undefined in the MIPS architecture but deterministic on the R5900; step()
// implements the rule derived from real-hardware recordings (M1.14, comment above step()) and
// logs the first occurrence. The lifter still refuses such functions (they run here).
//
// Cycles: ctx->cycles += cycles(op) for every instruction actually executed. ctx->trace is
// never touched: interpreted cycles count only in cycles_total (dispatch derives it from
// ctx->cycles at exit).
//
// Semantics helpers: every rule above that is not a plain 64-bit operation (sign extension,
// shift masking, MULT/DIV/MADD placement and the divide-by-zero convention, the unaligned
// merges, the SA transfers) is implemented once in ps2/r5900_ops.h and called from here. The
// emitter renders calls to the same functions, so translated code agrees with this oracle by
// construction (tests/unit/r5900_ops_test.cpp checks the helpers directly; the tests in
// tests/unit/interp_test.cpp are the independent, hand-written expectations).
#include "ps2/interp.h"

#include <cstdio>
#include <cstring>

#include "lift/r5900/decode.h"
#include "ps2/dmac.h"
#include "ps2/events.h"
#include "ps2/kernel.h"
#include "ps2/r5900_ops.h"
#include "recomp/mem.h"

namespace ps2 {
namespace {

using recomp::rt::Ctx;
using recomp::rt::EntryTable;
using recomp::rt::lookup;
using recomp::r5900::Decoded;
using recomp::r5900::Group;
using recomp::r5900::Op;

// ---------------------------------------------------------------------------- exit codes
constexpr int kExitSyscall = 250;
constexpr int kExitBreak = 251;
constexpr int kExitTrap = 252;
constexpr int kExitUnimplemented = 253;
constexpr int kExitFetchFault = 254;
constexpr int kExitInvalid = 255;

// COP0 Status bits (ps2tek "COP0 Status register").
constexpr u32 kStatusExl = ops::kCop0StatusExl;
constexpr u32 kStatusEie = ops::kCop0StatusEie;

// --------------------------------------------------------------------------- sign helpers
using ops::sext16;
using ops::sext32;
using ops::sext8;

// ------------------------------------------------------------------------ register access
inline u64 r64(const Ctx* ctx, u8 r) { return ctx->gpr[r].d[0]; }
inline u32 r32(const Ctx* ctx, u8 r) { return ctx->gpr[r].w[0]; }
inline s64 rs64(const Ctx* ctx, u8 r) { return static_cast<s64>(ctx->gpr[r].d[0]); }
inline s32 rs32(const Ctx* ctx, u8 r) { return static_cast<s32>(ctx->gpr[r].w[0]); }

/// 64-bit write to the low half; the upper 64 bits are preserved. $zero is skipped.
inline void set64(Ctx* ctx, u8 r, u64 v) {
    if (r != 0) ctx->gpr[r].d[0] = v;
}
/// 32-bit result: sign-extended into the low 64 bits.
inline void set32(Ctx* ctx, u8 r, u32 v) { set64(ctx, r, sext32(v)); }
/// Full quadword write (LQ and every MMI result).
inline void set128(Ctx* ctx, u8 r, const u128& v) {
    if (r != 0) ctx->gpr[r] = v;
}
/// Whole 128-bit register read (gpr[0] is always zero, so $zero needs no special case).
inline const u128& r128(const Ctx* ctx, u8 r) { return ctx->gpr[r]; }
/// HI/LO written whole, as the parallel divides and PMTHL return them.
inline void set_hilo128(Ctx* ctx, const ops::HiLo128& m) {
    ctx->lo = m.lo;
    ctx->hi = m.hi;
}
/// The parallel multiply family: HI/LO whole, then rd (skipped for $zero).
inline void set_mulhilo128(Ctx* ctx, u8 rd, const ops::MulHiLo128& m) {
    ctx->lo = m.lo;
    ctx->hi = m.hi;
    set128(ctx, rd, m.rd);
}

// ------------------------------------------------------------------------------- logging
void stop(Ctx* ctx, int code) {
    ctx->exit_code = code;
    ctx->exited = true;
}

void unimplemented(Ctx* ctx, const Decoded& d, u32 pc) {
    std::fprintf(stderr, "interp: unimplemented %s (word 0x%08x) at pc=0x%08x\n",
                 recomp::r5900::mnemonic(d.op), d.word, pc);
    stop(ctx, kExitUnimplemented);
}

void invalid(Ctx* ctx, const Decoded& d, u32 pc) {
    std::fprintf(stderr, "interp: invalid encoding 0x%08x at pc=0x%08x\n", d.word, pc);
    stop(ctx, kExitInvalid);
}

// One-shot diagnostics: each fires once per process so a hot loop cannot flood stderr.
bool g_logged_cop0_read[32];
bool g_logged_cop0_write[32];
bool g_logged_eret;
bool g_logged_tlb;
bool g_logged_branch_in_slot;
bool g_logged_cmsar1;
bool g_logged_fbrst;

// ------------------------------------------------------------------------------- COP2
/// VF read: register 0 is the constant (0, 0, 0, 1.0) (ops::kVf0), never the storage.
inline const u128& vf(const Ctx* ctx, u8 n) { return n == 0 ? ops::kVf0 : ctx->vf[n]; }
/// VF write: vf0 is read-only.
inline void set_vf(Ctx* ctx, u8 n, const u128& v) {
    if (n != 0) ctx->vf[n] = v;
}
/// VI (integer register) read / write; the instruction fields are 5 bits, VI numbers 4.
inline u32 vi(const Ctx* ctx, u8 n) { return ctx->vi[n & 15u]; }
inline void set_vi(Ctx* ctx, u8 n, u32 v) {
    if ((n & 15u) != 0) ctx->vi[n & 15u] = v & 0xFFFFu;
}

// --------------------------------------------------------------------------- mult / div
// `lane` is 0 for the classic HI/LO pipeline and 1 for HI1/LO1 (MULT1/DIV1 family). The
// arithmetic (incl. the R5900's LO copy into rd and the divide-by-zero convention) is
// ops::mult32 / multu32 / madd32 / maddu32 / div32 / divu32; this only places the result.
void set_muldiv(Ctx* ctx, int lane, const ops::MulDiv& m) {
    ctx->lo.d[lane] = m.lo;
    ctx->hi.d[lane] = m.hi;
}

/// MULT/MULTU/MADD/MADDU (and the pipeline-1 twins) also copy LO into rd when rd != 0.
void set_muldiv_rd(Ctx* ctx, int lane, u8 rd, const ops::MulDiv& m) {
    set_muldiv(ctx, lane, m);
    set64(ctx, rd, m.lo);
}

/// The low words of the current HI/LO lane, the MADD accumulator inputs: ops::madd_acc_word,
/// the same helper the emitter renders.
u32 hi_lo32(const Ctx* ctx, int lane) { return ops::madd_acc_word(ctx->hi, lane); }
u32 lo_lo32(const Ctx* ctx, int lane) { return ops::madd_acc_word(ctx->lo, lane); }

// ------------------------------------------------------------------------------- COP0
// The register model is ps2::ops::cop0_mfc0 / cop0_mtc0 (r5900_ops.h), shared with emitted code.
// Here only the once-per-register log for what it does not model. ctx->cycles already includes
// the accessing instruction (step() adds it before exec), so `pending` is 0.
u32 cop0_read(Ctx* ctx, u32 word) {
    const u8 reg = static_cast<u8>((word >> 11) & 31u);
    if (!ops::cop0_modelled(reg) && !g_logged_cop0_read[reg]) {
        g_logged_cop0_read[reg] = true;
        std::fprintf(stderr, "interp: mfc0 $%u not modelled, reads 0\n", reg);
    }
    return ops::cop0_mfc0(ctx, word, 0);
}

void cop0_write(Ctx* ctx, u32 word, u32 v) {
    const u8 reg = static_cast<u8>((word >> 11) & 31u);
    if (!ops::cop0_modelled(reg) && !g_logged_cop0_write[reg]) {
        g_logged_cop0_write[reg] = true;
        std::fprintf(stderr, "interp: mtc0 $%u not modelled, write ignored\n", reg);
    }
    ops::cop0_mtc0(ctx, word, v, 0);
}

// ------------------------------------------------------------------------------ execute
/// What an instruction did to control flow. `Next` also covers ordinary instructions.
enum class Flow { Next, Taken, Annul };

struct Exec {
    Flow flow = Flow::Next;
    u32 target = 0;
};

constexpr Exec next() { return Exec{Flow::Next, 0}; }
constexpr Exec taken(u32 target) { return Exec{Flow::Taken, target}; }

/// Branch outcome from a condition: taken -> target; not taken -> fall through, or annul the
/// delay slot for the likely forms.
Exec branch(const Decoded& d, u32 pc, bool cond) {
    if (cond) return taken(recomp::r5900::branch_target(pc, d));
    return Exec{d.is_likely ? Flow::Annul : Flow::Next, 0};
}

void trap_if(Ctx* ctx, const Decoded& d, u32 pc, bool cond) {
    if (!cond) return;
    std::fprintf(stderr, "interp: trap %s (code %u) at pc=0x%08x\n", recomp::r5900::mnemonic(d.op),
                 d.code, pc);
    stop(ctx, kExitTrap);
}

/// Executes one decoded instruction located at `pc`. Never advances ctx->pc itself (the
/// caller does, using the returned Flow), so delay slots can be sequenced by interp_step.
Exec exec(Ctx* ctx, const Decoded& d, u32 pc) {
    // Groups with no per-op semantics. (MMI, COP1 and COP2 macro mode are implemented: see the
    // "MMI", "COP1" and "COP2" cases below.)
    switch (d.group) {
    case Group::Invalid:
        invalid(ctx, d, pc);
        return next();
    case Group::Nop:    // SYNC, PREF
    case Group::Cache:  // CACHE: no cache model
        return next();
    default:
        break;
    }

    const u8 rs = d.rs, rt = d.rt, rd = d.rd, sa = d.sa;
    const s32 imm = d.imm;
    // Effective address for loads/stores: 32-bit base + sign-extended offset, wrapping.
    const u32 ea = r32(ctx, rs) + static_cast<u32>(imm);

    switch (d.op) {
    // ------------------------------------------------------------------- 32-bit ALU
    case Op::ADD:
    case Op::ADDU:
        set64(ctx, rd, ops::add32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::SUB:
    case Op::SUBU:
        set64(ctx, rd, ops::sub32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::ADDI:
    case Op::ADDIU:
        set64(ctx, rt, ops::add32(r32(ctx, rs), static_cast<u32>(imm)));
        return next();
    case Op::LUI:
        set64(ctx, rt, ops::lui(static_cast<u32>(imm)));
        return next();
    case Op::SLT:
        set64(ctx, rd, ops::slt64(r64(ctx, rs), r64(ctx, rt)));
        return next();
    case Op::SLTU:
        set64(ctx, rd, ops::sltu64(r64(ctx, rs), r64(ctx, rt)));
        return next();
    case Op::SLTI:
        set64(ctx, rt, ops::slt64(r64(ctx, rs), static_cast<u64>(static_cast<s64>(imm))));
        return next();
    case Op::SLTIU:
        set64(ctx, rt, ops::sltu64(r64(ctx, rs), static_cast<u64>(static_cast<s64>(imm))));
        return next();
    case Op::AND:
        set64(ctx, rd, r64(ctx, rs) & r64(ctx, rt));
        return next();
    case Op::OR:
        set64(ctx, rd, r64(ctx, rs) | r64(ctx, rt));
        return next();
    case Op::XOR:
        set64(ctx, rd, r64(ctx, rs) ^ r64(ctx, rt));
        return next();
    case Op::NOR:
        set64(ctx, rd, ~(r64(ctx, rs) | r64(ctx, rt)));
        return next();
    case Op::ANDI:  // imm is already zero-extended by the decoder (RtRsUImm)
        set64(ctx, rt, r64(ctx, rs) & static_cast<u64>(static_cast<u32>(imm)));
        return next();
    case Op::ORI:
        set64(ctx, rt, r64(ctx, rs) | static_cast<u64>(static_cast<u32>(imm)));
        return next();
    case Op::XORI:
        set64(ctx, rt, r64(ctx, rs) ^ static_cast<u64>(static_cast<u32>(imm)));
        return next();
    case Op::MOVZ:
        if (r64(ctx, rt) == 0) set64(ctx, rd, r64(ctx, rs));
        return next();
    case Op::MOVN:
        if (r64(ctx, rt) != 0) set64(ctx, rd, r64(ctx, rs));
        return next();
    case Op::MFSA:
        set32(ctx, rd, ctx->sa);
        return next();
    case Op::MTSA:
        ctx->sa = ops::mtsa(r32(ctx, rs));
        return next();
    case Op::MTSAB:  // byte shift amount: SA = (rs ^ imm) & 15 (bytes, see r5900_ops.h)
        ctx->sa = ops::mtsab(r32(ctx, rs), static_cast<u32>(imm));
        return next();
    case Op::MTSAH:  // halfword shift amount: SA = ((rs ^ imm) & 7) * 2 (bytes)
        ctx->sa = ops::mtsah(r32(ctx, rs), static_cast<u32>(imm));
        return next();

    // ------------------------------------------------------------------- 64-bit ALU
    case Op::DADD:
    case Op::DADDU:
        set64(ctx, rd, ops::add64(r64(ctx, rs), r64(ctx, rt)));
        return next();
    case Op::DSUB:
    case Op::DSUBU:
        set64(ctx, rd, ops::sub64(r64(ctx, rs), r64(ctx, rt)));
        return next();
    case Op::DADDI:
    case Op::DADDIU:
        set64(ctx, rt, ops::add64(r64(ctx, rs), static_cast<u64>(static_cast<s64>(imm))));
        return next();

    // ----------------------------------------------------------------------- shifts
    case Op::SLL:
        set64(ctx, rd, ops::sll32(r32(ctx, rt), sa));
        return next();
    case Op::SRL:
        set64(ctx, rd, ops::srl32(r32(ctx, rt), sa));
        return next();
    case Op::SRA:
        set64(ctx, rd, ops::sra32(r32(ctx, rt), sa));
        return next();
    case Op::SLLV:
        set64(ctx, rd, ops::sll32(r32(ctx, rt), r32(ctx, rs)));
        return next();
    case Op::SRLV:
        set64(ctx, rd, ops::srl32(r32(ctx, rt), r32(ctx, rs)));
        return next();
    case Op::SRAV:
        set64(ctx, rd, ops::sra32(r32(ctx, rt), r32(ctx, rs)));
        return next();
    case Op::DSLL:
        set64(ctx, rd, ops::dsll(r64(ctx, rt), sa));
        return next();
    case Op::DSRL:
        set64(ctx, rd, ops::dsrl(r64(ctx, rt), sa));
        return next();
    case Op::DSRA:
        set64(ctx, rd, ops::dsra(r64(ctx, rt), sa));
        return next();
    case Op::DSLL32:
        set64(ctx, rd, ops::dsll32(r64(ctx, rt), sa));
        return next();
    case Op::DSRL32:
        set64(ctx, rd, ops::dsrl32(r64(ctx, rt), sa));
        return next();
    case Op::DSRA32:
        set64(ctx, rd, ops::dsra32(r64(ctx, rt), sa));
        return next();
    case Op::DSLLV:
        set64(ctx, rd, ops::dsll(r64(ctx, rt), r32(ctx, rs)));
        return next();
    case Op::DSRLV:
        set64(ctx, rd, ops::dsrl(r64(ctx, rt), r32(ctx, rs)));
        return next();
    case Op::DSRAV:
        set64(ctx, rd, ops::dsra(r64(ctx, rt), r32(ctx, rs)));
        return next();

    // --------------------------------------------------------------- HI/LO, mult/div
    case Op::MFHI:
        set64(ctx, rd, ctx->hi.d[0]);
        return next();
    case Op::MFLO:
        set64(ctx, rd, ctx->lo.d[0]);
        return next();
    case Op::MTHI:
        ctx->hi.d[0] = r64(ctx, rs);
        return next();
    case Op::MTLO:
        ctx->lo.d[0] = r64(ctx, rs);
        return next();
    case Op::MFHI1:
        set64(ctx, rd, ctx->hi.d[1]);
        return next();
    case Op::MFLO1:
        set64(ctx, rd, ctx->lo.d[1]);
        return next();
    case Op::MTHI1:
        ctx->hi.d[1] = r64(ctx, rs);
        return next();
    case Op::MTLO1:
        ctx->lo.d[1] = r64(ctx, rs);
        return next();
    case Op::MULT:
        set_muldiv_rd(ctx, 0, rd, ops::mult32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MULTU:
        set_muldiv_rd(ctx, 0, rd, ops::multu32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MULT1:
        set_muldiv_rd(ctx, 1, rd, ops::mult32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MULTU1:
        set_muldiv_rd(ctx, 1, rd, ops::multu32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MADD:
        set_muldiv_rd(ctx, 0, rd, ops::madd32(hi_lo32(ctx, 0), lo_lo32(ctx, 0), r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MADDU:
        set_muldiv_rd(ctx, 0, rd, ops::maddu32(hi_lo32(ctx, 0), lo_lo32(ctx, 0), r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MADD1:
        set_muldiv_rd(ctx, 1, rd, ops::madd32(hi_lo32(ctx, 1), lo_lo32(ctx, 1), r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::MADDU1:
        set_muldiv_rd(ctx, 1, rd, ops::maddu32(hi_lo32(ctx, 1), lo_lo32(ctx, 1), r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::DIV:
        set_muldiv(ctx, 0, ops::div32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::DIVU:
        set_muldiv(ctx, 0, ops::divu32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::DIV1:
        set_muldiv(ctx, 1, ops::div32(r32(ctx, rs), r32(ctx, rt)));
        return next();
    case Op::DIVU1:
        set_muldiv(ctx, 1, ops::divu32(r32(ctx, rs), r32(ctx, rt)));
        return next();

    // -------------------------------------------------------------------------- MMI
    // Every MMI op reads whole 128-bit registers and writes all 128 bits of rd (set128), the
    // lane rules being ps2::ops (r5900_ops.h, "MMI" section). The HI/LO-producing forms write
    // both u128 registers exactly as the helper returns them.
    case Op::PLZCW:  // 64-bit result: the upper half of rd is kept (r5900_ops.h)
        set64(ctx, rd, ops::plzcw(r64(ctx, rs)));
        return next();
    case Op::PMFHL_LW:
        set128(ctx, rd, ops::pmfhl_lw(ctx->hi, ctx->lo));
        return next();
    case Op::PMFHL_UW:
        set128(ctx, rd, ops::pmfhl_uw(ctx->hi, ctx->lo));
        return next();
    case Op::PMFHL_SLW:
        set128(ctx, rd, ops::pmfhl_slw(ctx->hi, ctx->lo));
        return next();
    case Op::PMFHL_LH:
        set128(ctx, rd, ops::pmfhl_lh(ctx->hi, ctx->lo));
        return next();
    case Op::PMFHL_SH:
        set128(ctx, rd, ops::pmfhl_sh(ctx->hi, ctx->lo));
        return next();
    case Op::PMTHL_LW:
        set_hilo128(ctx, ops::pmthl_lw(ctx->hi, ctx->lo, r128(ctx, rs)));
        return next();
    case Op::PSLLH:
        set128(ctx, rd, ops::psllh(r128(ctx, rt), sa));
        return next();
    case Op::PSRLH:
        set128(ctx, rd, ops::psrlh(r128(ctx, rt), sa));
        return next();
    case Op::PSRAH:
        set128(ctx, rd, ops::psrah(r128(ctx, rt), sa));
        return next();
    case Op::PSLLW:
        set128(ctx, rd, ops::psllw(r128(ctx, rt), sa));
        return next();
    case Op::PSRLW:
        set128(ctx, rd, ops::psrlw(r128(ctx, rt), sa));
        return next();
    case Op::PSRAW:
        set128(ctx, rd, ops::psraw(r128(ctx, rt), sa));
        return next();
    // MMI0
    case Op::PADDW:
        set128(ctx, rd, ops::paddw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBW:
        set128(ctx, rd, ops::psubw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PCGTW:
        set128(ctx, rd, ops::pcgtw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMAXW:
        set128(ctx, rd, ops::pmaxw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDH:
        set128(ctx, rd, ops::paddh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBH:
        set128(ctx, rd, ops::psubh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PCGTH:
        set128(ctx, rd, ops::pcgth(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMAXH:
        set128(ctx, rd, ops::pmaxh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDB:
        set128(ctx, rd, ops::paddb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBB:
        set128(ctx, rd, ops::psubb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PCGTB:
        set128(ctx, rd, ops::pcgtb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDSW:
        set128(ctx, rd, ops::paddsw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBSW:
        set128(ctx, rd, ops::psubsw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXTLW:
        set128(ctx, rd, ops::pextlw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PPACW:
        set128(ctx, rd, ops::ppacw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDSH:
        set128(ctx, rd, ops::paddsh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBSH:
        set128(ctx, rd, ops::psubsh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXTLH:
        set128(ctx, rd, ops::pextlh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PPACH:
        set128(ctx, rd, ops::ppach(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDSB:
        set128(ctx, rd, ops::paddsb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBSB:
        set128(ctx, rd, ops::psubsb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXTLB:
        set128(ctx, rd, ops::pextlb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PPACB:
        set128(ctx, rd, ops::ppacb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXT5:
        set128(ctx, rd, ops::pext5(r128(ctx, rt)));
        return next();
    case Op::PPAC5:
        set128(ctx, rd, ops::ppac5(r128(ctx, rt)));
        return next();
    // MMI1
    case Op::PABSW:
        set128(ctx, rd, ops::pabsw(r128(ctx, rt)));
        return next();
    case Op::PCEQW:
        set128(ctx, rd, ops::pceqw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMINW:
        set128(ctx, rd, ops::pminw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADSBH:
        set128(ctx, rd, ops::padsbh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PABSH:
        set128(ctx, rd, ops::pabsh(r128(ctx, rt)));
        return next();
    case Op::PCEQH:
        set128(ctx, rd, ops::pceqh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMINH:
        set128(ctx, rd, ops::pminh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PCEQB:
        set128(ctx, rd, ops::pceqb(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDUW:
        set128(ctx, rd, ops::padduw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBUW:
        set128(ctx, rd, ops::psubuw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXTUW:
        set128(ctx, rd, ops::pextuw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDUH:
        set128(ctx, rd, ops::padduh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBUH:
        set128(ctx, rd, ops::psubuh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXTUH:
        set128(ctx, rd, ops::pextuh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PADDUB:
        set128(ctx, rd, ops::paddub(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSUBUB:
        set128(ctx, rd, ops::psubub(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXTUB:
        set128(ctx, rd, ops::pextub(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::QFSRV:
        set128(ctx, rd, ops::qfsrv(r128(ctx, rs), r128(ctx, rt), ctx->sa));
        return next();
    // MMI2
    case Op::PMADDW:
        set_mulhilo128(ctx, rd, ops::pmaddw(ctx->hi, ctx->lo, r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSLLVW:
        set128(ctx, rd, ops::psllvw(r128(ctx, rt), r128(ctx, rs)));
        return next();
    case Op::PSRLVW:
        set128(ctx, rd, ops::psrlvw(r128(ctx, rt), r128(ctx, rs)));
        return next();
    case Op::PMSUBW:
        set_mulhilo128(ctx, rd, ops::pmsubw(ctx->hi, ctx->lo, r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMFHI:
        set128(ctx, rd, ctx->hi);
        return next();
    case Op::PMFLO:
        set128(ctx, rd, ctx->lo);
        return next();
    case Op::PINTH:
        set128(ctx, rd, ops::pinth(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMULTW:
        set_mulhilo128(ctx, rd, ops::pmultw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PDIVW:
        set_hilo128(ctx, ops::pdivw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PCPYLD:
        set128(ctx, rd, ops::pcpyld(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMADDH:
        set_mulhilo128(ctx, rd, ops::pmaddh(ctx->hi, ctx->lo, r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PHMADH:
        set_mulhilo128(ctx, rd, ops::phmadh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PAND:
        set128(ctx, rd, ops::pand(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PXOR:
        set128(ctx, rd, ops::pxor(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMSUBH:
        set_mulhilo128(ctx, rd, ops::pmsubh(ctx->hi, ctx->lo, r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PHMSBH:
        set_mulhilo128(ctx, rd, ops::phmsbh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXEH:
        set128(ctx, rd, ops::pexeh(r128(ctx, rt)));
        return next();
    case Op::PREVH:
        set128(ctx, rd, ops::prevh(r128(ctx, rt)));
        return next();
    case Op::PMULTH:
        set_mulhilo128(ctx, rd, ops::pmulth(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PDIVBW:
        set_hilo128(ctx, ops::pdivbw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXEW:
        set128(ctx, rd, ops::pexew(r128(ctx, rt)));
        return next();
    case Op::PROT3W:
        set128(ctx, rd, ops::prot3w(r128(ctx, rt)));
        return next();
    // MMI3
    case Op::PMADDUW:
        set_mulhilo128(ctx, rd, ops::pmadduw(ctx->hi, ctx->lo, r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PSRAVW:
        set128(ctx, rd, ops::psravw(r128(ctx, rt), r128(ctx, rs)));
        return next();
    case Op::PMTHI:
        ctx->hi = r128(ctx, rs);
        return next();
    case Op::PMTLO:
        ctx->lo = r128(ctx, rs);
        return next();
    case Op::PINTEH:
        set128(ctx, rd, ops::pinteh(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PMULTUW:
        set_mulhilo128(ctx, rd, ops::pmultuw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PDIVUW:
        set_hilo128(ctx, ops::pdivuw(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PCPYUD:
        set128(ctx, rd, ops::pcpyud(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::POR:
        set128(ctx, rd, ops::por(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PNOR:
        set128(ctx, rd, ops::pnor(r128(ctx, rs), r128(ctx, rt)));
        return next();
    case Op::PEXCH:
        set128(ctx, rd, ops::pexch(r128(ctx, rt)));
        return next();
    case Op::PCPYH:
        set128(ctx, rd, ops::pcpyh(r128(ctx, rt)));
        return next();
    case Op::PEXCW:
        set128(ctx, rd, ops::pexcw(r128(ctx, rt)));
        return next();

    // ------------------------------------------------------------------------ loads
    case Op::LB:
        set64(ctx, rt, sext8(recomp::rt::mem_read8(ctx, ea)));
        return next();
    case Op::LBU:
        set64(ctx, rt, recomp::rt::mem_read8(ctx, ea));
        return next();
    case Op::LH:
        set64(ctx, rt, sext16(recomp::rt::mem_read16(ctx, ea)));
        return next();
    case Op::LHU:
        set64(ctx, rt, recomp::rt::mem_read16(ctx, ea));
        return next();
    case Op::LW:
        set32(ctx, rt, recomp::rt::mem_read32(ctx, ea));
        return next();
    case Op::LWU:
        set64(ctx, rt, recomp::rt::mem_read32(ctx, ea));
        return next();
    case Op::LD:
        set64(ctx, rt, recomp::rt::mem_read64(ctx, ea));
        return next();
    case Op::LQ:  // mem_read128 masks the low 4 address bits
        set128(ctx, rt, recomp::rt::mem_read128(ctx, ea));
        return next();
    case Op::LWL: {
        const u32 word = recomp::rt::mem_read32(ctx, ea & ~3u);
        set32(ctx, rt, ops::lwl_merge(word, ea & 3u, r32(ctx, rt)));
        return next();
    }
    case Op::LWR: {
        const u32 word = recomp::rt::mem_read32(ctx, ea & ~3u);
        set64(ctx, rt, ops::lwr_load(word, ea & 3u, r64(ctx, rt)));  // upper word rule: ops::lwr_load
        return next();
    }
    case Op::LDL: {
        const u64 dw = recomp::rt::mem_read64(ctx, ea & ~7u);
        set64(ctx, rt, ops::ldl_merge(dw, ea & 7u, r64(ctx, rt)));
        return next();
    }
    case Op::LDR: {
        const u64 dw = recomp::rt::mem_read64(ctx, ea & ~7u);
        set64(ctx, rt, ops::ldr_merge(dw, ea & 7u, r64(ctx, rt)));
        return next();
    }

    // ----------------------------------------------------------------------- stores
    case Op::SB:
        recomp::rt::mem_write8(ctx, ea, static_cast<u8>(r32(ctx, rt)));
        return next();
    case Op::SH:
        recomp::rt::mem_write16(ctx, ea, static_cast<u16>(r32(ctx, rt)));
        return next();
    case Op::SW:
        recomp::rt::mem_write32(ctx, ea, r32(ctx, rt));
        return next();
    case Op::SD:
        recomp::rt::mem_write64(ctx, ea, r64(ctx, rt));
        return next();
    case Op::SQ:  // mem_write128 masks the low 4 address bits
        recomp::rt::mem_write128(ctx, ea, ctx->gpr[rt]);
        return next();
    case Op::SWL: {
        const u32 a = ea & ~3u;
        const u32 mem = recomp::rt::mem_read32(ctx, a);
        recomp::rt::mem_write32(ctx, a, ops::swl_merge(r32(ctx, rt), ea & 3u, mem));
        return next();
    }
    case Op::SWR: {
        const u32 a = ea & ~3u;
        const u32 mem = recomp::rt::mem_read32(ctx, a);
        recomp::rt::mem_write32(ctx, a, ops::swr_merge(r32(ctx, rt), ea & 3u, mem));
        return next();
    }
    case Op::SDL: {
        const u32 a = ea & ~7u;
        const u64 mem = recomp::rt::mem_read64(ctx, a);
        recomp::rt::mem_write64(ctx, a, ops::sdl_merge(r64(ctx, rt), ea & 7u, mem));
        return next();
    }
    case Op::SDR: {
        const u32 a = ea & ~7u;
        const u64 mem = recomp::rt::mem_read64(ctx, a);
        recomp::rt::mem_write64(ctx, a, ops::sdr_merge(r64(ctx, rt), ea & 7u, mem));
        return next();
    }

    // ------------------------------------------------------------------------ jumps
    case Op::J:
        return taken(recomp::r5900::branch_target(pc, d));
    case Op::JAL:
        set64(ctx, 31, ops::link_address(pc));
        return taken(recomp::r5900::branch_target(pc, d));
    case Op::JR:
        return taken(r32(ctx, rs));
    case Op::JALR: {
        const u32 target = r32(ctx, rs);  // read before the link write: rd may equal rs
        set64(ctx, rd, ops::link_address(pc));
        return taken(target);
    }

    // --------------------------------------------------------------------- branches
    case Op::BEQ:
    case Op::BEQL:
        return branch(d, pc, r64(ctx, rs) == r64(ctx, rt));
    case Op::BNE:
    case Op::BNEL:
        return branch(d, pc, r64(ctx, rs) != r64(ctx, rt));
    case Op::BLEZ:
    case Op::BLEZL:
        return branch(d, pc, rs64(ctx, rs) <= 0);
    case Op::BGTZ:
    case Op::BGTZL:
        return branch(d, pc, rs64(ctx, rs) > 0);
    case Op::BLTZ:
    case Op::BLTZL:
        return branch(d, pc, rs64(ctx, rs) < 0);
    case Op::BGEZ:
    case Op::BGEZL:
        return branch(d, pc, rs64(ctx, rs) >= 0);
    case Op::BLTZAL:
    case Op::BLTZALL: {  // the link is written whether or not the branch is taken
        const bool cond = rs64(ctx, rs) < 0;
        set64(ctx, 31, ops::link_address(pc));
        return branch(d, pc, cond);
    }
    case Op::BGEZAL:
    case Op::BGEZALL: {
        const bool cond = rs64(ctx, rs) >= 0;
        set64(ctx, 31, ops::link_address(pc));
        return branch(d, pc, cond);
    }
    // BC1x test FCR31.C (ps2/r5900_ops.h); the likely forms annul the slot when not taken.
    case Op::BC1F:
    case Op::BC1FL:
        return branch(d, pc, !ops::fpu_cond(ctx->fcr31));
    case Op::BC1T:
    case Op::BC1TL:
        return branch(d, pc, ops::fpu_cond(ctx->fcr31));
    // BC2x test "VU0 busy" (VPU-STAT bit 0), never set at M1: BC2F always taken (r5900_ops.h).
    case Op::BC2F:
    case Op::BC2FL:
        return branch(d, pc, !ops::vu0_busy(ctx->vi[ops::kViVpuStat]));
    case Op::BC2T:
    case Op::BC2TL:
        return branch(d, pc, ops::vu0_busy(ctx->vi[ops::kViVpuStat]));
    // BC0x test CPCOND0: the DMAC's ((~D_PCR.CPC | D_STAT.CIS) & 0x3FF) == 0x3FF (ps2/dmac.h,
    // M2.3; libdma's dma_wait_fast spins on it).
    case Op::BC0F:
    case Op::BC0FL:
        return branch(d, pc, !dmac::cpcond0(ctx, 0u));
    case Op::BC0T:
    case Op::BC0TL:
        return branch(d, pc, dmac::cpcond0(ctx, 0u));

    // ------------------------------------------------------------------------ traps
    case Op::TGE:
        trap_if(ctx, d, pc, rs64(ctx, rs) >= rs64(ctx, rt));
        return next();
    case Op::TGEU:
        trap_if(ctx, d, pc, r64(ctx, rs) >= r64(ctx, rt));
        return next();
    case Op::TLT:
        trap_if(ctx, d, pc, rs64(ctx, rs) < rs64(ctx, rt));
        return next();
    case Op::TLTU:
        trap_if(ctx, d, pc, r64(ctx, rs) < r64(ctx, rt));
        return next();
    case Op::TEQ:
        trap_if(ctx, d, pc, r64(ctx, rs) == r64(ctx, rt));
        return next();
    case Op::TNE:
        trap_if(ctx, d, pc, r64(ctx, rs) != r64(ctx, rt));
        return next();
    case Op::TGEI:
        trap_if(ctx, d, pc, rs64(ctx, rs) >= static_cast<s64>(imm));
        return next();
    case Op::TGEIU:
        trap_if(ctx, d, pc, r64(ctx, rs) >= static_cast<u64>(static_cast<s64>(imm)));
        return next();
    case Op::TLTI:
        trap_if(ctx, d, pc, rs64(ctx, rs) < static_cast<s64>(imm));
        return next();
    case Op::TLTIU:
        trap_if(ctx, d, pc, r64(ctx, rs) < static_cast<u64>(static_cast<s64>(imm)));
        return next();
    case Op::TEQI:
        trap_if(ctx, d, pc, rs64(ctx, rs) == static_cast<s64>(imm));
        return next();
    case Op::TNEI:
        trap_if(ctx, d, pc, rs64(ctx, rs) != static_cast<s64>(imm));
        return next();

    // ------------------------------------------------------------- syscall / break
    case Op::SYSCALL:
        // ps2sdk convention: the syscall number is in $v1 ($3), negative for the i-variants.
        // Kernel HLE (ps2/kernel.h): when handled it leaves ctx->pc at the next pc to run
        // (pc + 4, another thread, or an interrupt handler); SYSCALL has no delay slot.
        if (kernel_syscall(ctx)) return taken(ctx->pc);
        std::fprintf(stderr, "interp: unhandled syscall %d at pc=0x%08x\n", rs32(ctx, 3), pc);
        stop(ctx, kExitSyscall);
        return next();
    case Op::BREAK:
        std::fprintf(stderr, "interp: break (code 0x%x) at pc=0x%08x\n", d.code, pc);
        stop(ctx, kExitBreak);
        return next();

    // ------------------------------------------------------------------------- COP1
    // Register-file and FCR31 rules: ps2::ops COP1 section (r5900_ops.h). fs/ft/fd are the
    // decoder's COP1 aliases; LWC1/SWC1 use rs as the base and ft as the FPR.
    case Op::LWC1:
        ctx->fpr[d.ft] = recomp::rt::mem_read32(ctx, ea);
        return next();
    case Op::SWC1:
        recomp::rt::mem_write32(ctx, ea, ctx->fpr[d.ft]);
        return next();
    case Op::MFC1:  // 32-bit result: sign-extended into the low 64 bits (transfer.expected)
        set32(ctx, rt, ctx->fpr[d.fs]);
        return next();
    case Op::MTC1:
        ctx->fpr[d.fs] = r32(ctx, rt);
        return next();
    case Op::CFC1:
        set32(ctx, rt, ops::cfc1(ctx->fcr31, d.fs));
        return next();
    case Op::CTC1:
        ctx->fcr31 = ops::ctc1(ctx->fcr31, d.fs, r32(ctx, rt));
        return next();
    case Op::ADD_S:
        ctx->fpr[d.fd] = ops::add_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::SUB_S:
        ctx->fpr[d.fd] = ops::sub_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::MUL_S:
        ctx->fpr[d.fd] = ops::mul_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::DIV_S:
        ctx->fpr[d.fd] = ops::div_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::SQRT_S:  // the R5900 reads ft
        ctx->fpr[d.fd] = ops::sqrt_s(ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::RSQRT_S:
        ctx->fpr[d.fd] = ops::rsqrt_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::ABS_S:
        ctx->fpr[d.fd] = ops::abs_s(ctx->fpr[d.fs]);
        return next();
    case Op::MOV_S:
        ctx->fpr[d.fd] = ctx->fpr[d.fs];
        return next();
    case Op::NEG_S:
        ctx->fpr[d.fd] = ops::neg_s(ctx->fpr[d.fs]);
        return next();
    case Op::ADDA_S:
        ctx->acc = ops::add_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::SUBA_S:
        ctx->acc = ops::sub_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::MULA_S:
        ctx->acc = ops::mul_s(ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::MADD_S:
        ctx->fpr[d.fd] = ops::madd_s(ctx->acc, ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::MSUB_S:
        ctx->fpr[d.fd] = ops::msub_s(ctx->acc, ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::MADDA_S:
        ctx->acc = ops::madd_s(ctx->acc, ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::MSUBA_S:
        ctx->acc = ops::msub_s(ctx->acc, ctx->fpr[d.fs], ctx->fpr[d.ft], ctx->fcr31);
        return next();
    case Op::CVT_W_S:
        ctx->fpr[d.fd] = ops::cvt_w_s(ctx->fpr[d.fs]);
        return next();
    case Op::CVT_S_W:
        ctx->fpr[d.fd] = ops::cvt_s_w(ctx->fpr[d.fs]);
        return next();
    case Op::MAX_S:
        ctx->fpr[d.fd] = ops::max_s(ctx->fpr[d.fs], ctx->fpr[d.ft]);
        return next();
    case Op::MIN_S:
        ctx->fpr[d.fd] = ops::min_s(ctx->fpr[d.fs], ctx->fpr[d.ft]);
        return next();
    case Op::C_F_S:
        ctx->fcr31 = ops::c_f_s(ctx->fcr31);
        return next();
    case Op::C_EQ_S:
        ctx->fcr31 = ops::c_eq_s(ctx->fcr31, ctx->fpr[d.fs], ctx->fpr[d.ft]);
        return next();
    case Op::C_LT_S:
        ctx->fcr31 = ops::c_lt_s(ctx->fcr31, ctx->fpr[d.fs], ctx->fpr[d.ft]);
        return next();
    case Op::C_LE_S:
        ctx->fcr31 = ops::c_le_s(ctx->fcr31, ctx->fpr[d.fs], ctx->fpr[d.ft]);
        return next();

    // ------------------------------------------------------------------------- COP2
    // VU0 macro mode. Semantics: ps2::ops COP2 section (r5900_ops.h). Field roles per form
    // (decode.h): fd = sa, fs = rd, ft = rt; the integer forms use the same fields for id/is/it.
    // MAC = vi[17], status = vi[16], clipping = vi[18], R = vi[20], I = vi[21], Q = vi[22].
    // The .I interlock bit of the transfers is a no-op (VU0 never runs a micro program at M1).
    case Op::QMFC2:
        set128(ctx, rt, vf(ctx, d.fs));
        return next();
    case Op::QMTC2:
        set_vf(ctx, d.fs, r128(ctx, rt));
        return next();
    case Op::CFC2:
        set32(ctx, rt, ops::cfc2(ctx->vi, d.fs));
        return next();
    case Op::CTC2:
        ops::ctc2(ctx->vi, d.fs, r32(ctx, rt));
        if (d.fs == ops::kViCmsar1 && !g_logged_cmsar1) {
            g_logged_cmsar1 = true;
            std::fprintf(stderr, "interp: ctc2 to CMSAR1 at pc=0x%08x stored; VU1 micro program start not modelled (M5)\n", pc);
        }
        if (d.fs == ops::kViFbrst && !g_logged_fbrst) {
            g_logged_fbrst = true;
            std::fprintf(stderr, "interp: ctc2 to FBRST at pc=0x%08x ignored; VU reset/force-break not modelled\n", pc);
        }
        return next();
    case Op::LQC2:
        set_vf(ctx, d.ft, recomp::rt::mem_read128(ctx, ea));
        return next();
    case Op::SQC2:
        recomp::rt::mem_write128(ctx, ea, vf(ctx, d.ft));
        return next();

    // FMAC to fd: ADD/SUB/MUL/MADD/MSUB/MAX/MINI with ft, ft.bc, Q or I; OPMSUB.
    case Op::VADDbc:
    case Op::VSUBbc:
    case Op::VMULbc:
    case Op::VMADDbc:
    case Op::VMSUBbc:
    case Op::VMAXbc:
    case Op::VMINIbc:
    case Op::VADDq:
    case Op::VSUBq:
    case Op::VMULq:
    case Op::VMADDq:
    case Op::VMSUBq:
    case Op::VADDi:
    case Op::VSUBi:
    case Op::VMULi:
    case Op::VMADDi:
    case Op::VMSUBi:
    case Op::VMAXi:
    case Op::VMINIi:
    case Op::VADD:
    case Op::VSUB:
    case Op::VMUL:
    case Op::VMADD:
    case Op::VMSUB:
    case Op::VMAX:
    case Op::VMINI:
    case Op::VOPMSUB:
    // ... and the ACC forms.
    case Op::VADDAbc:
    case Op::VSUBAbc:
    case Op::VMULAbc:
    case Op::VMADDAbc:
    case Op::VMSUBAbc:
    case Op::VADDAq:
    case Op::VSUBAq:
    case Op::VMULAq:
    case Op::VMADDAq:
    case Op::VMSUBAq:
    case Op::VADDAi:
    case Op::VSUBAi:
    case Op::VMULAi:
    case Op::VMADDAi:
    case Op::VMSUBAi:
    case Op::VADDA:
    case Op::VSUBA:
    case Op::VMULA:
    case Op::VMADDA:
    case Op::VMSUBA:
    case Op::VOPMULA: {
        using recomp::r5900::Form;
        // Second operand: ft, ft broadcast, Q or I (the table's form and the op name say which).
        u128 t;
        switch (d.op) {
        case Op::VADDq: case Op::VSUBq: case Op::VMULq: case Op::VMADDq: case Op::VMSUBq:
        case Op::VADDAq: case Op::VSUBAq: case Op::VMULAq: case Op::VMADDAq: case Op::VMSUBAq:
            t = ops::vsplat(ctx->vi[ops::kViQ]);
            break;
        case Op::VADDi: case Op::VSUBi: case Op::VMULi: case Op::VMADDi: case Op::VMSUBi: case Op::VMAXi:
        case Op::VMINIi: case Op::VADDAi: case Op::VSUBAi: case Op::VMULAi: case Op::VMADDAi: case Op::VMSUBAi:
            t = ops::vsplat(ctx->vi[ops::kViI]);
            break;
        default:
            t = (d.form == Form::VFdFsFtBc || d.form == Form::VFsFtBc) ? ops::vbc(vf(ctx, d.ft), d.bc) : vf(ctx, d.ft);
            break;
        }
        const bool to_acc = d.form == Form::VFsFt || d.form == Form::VFsFtBc || d.form == Form::VFs;
        const u128 old = to_acc ? ctx->vacc : vf(ctx, d.fd);
        const u128& s = vf(ctx, d.fs);
        u32& mac = ctx->vi[ops::kViMac];
        u32& st = ctx->vi[ops::kViStatus];
        u128 r;
        switch (d.op) {
        case Op::VADDbc: case Op::VADDq: case Op::VADDi: case Op::VADD:
        case Op::VADDAbc: case Op::VADDAq: case Op::VADDAi: case Op::VADDA:
            r = ops::vadd(old, s, t, d.dest, mac, st);
            break;
        case Op::VSUBbc: case Op::VSUBq: case Op::VSUBi: case Op::VSUB:
        case Op::VSUBAbc: case Op::VSUBAq: case Op::VSUBAi: case Op::VSUBA:
            r = ops::vsub(old, s, t, d.dest, mac, st);
            break;
        case Op::VMULbc: case Op::VMULq: case Op::VMULi: case Op::VMUL:
        case Op::VMULAbc: case Op::VMULAq: case Op::VMULAi: case Op::VMULA:
            r = ops::vmul(old, s, t, d.dest, mac, st);
            break;
        case Op::VMADDbc: case Op::VMADDq: case Op::VMADDi: case Op::VMADD:
        case Op::VMADDAbc: case Op::VMADDAq: case Op::VMADDAi: case Op::VMADDA:
            r = ops::vmadd(old, ctx->vacc, s, t, d.dest, mac, st);
            break;
        case Op::VMSUBbc: case Op::VMSUBq: case Op::VMSUBi: case Op::VMSUB:
        case Op::VMSUBAbc: case Op::VMSUBAq: case Op::VMSUBAi: case Op::VMSUBA:
            r = ops::vmsub(old, ctx->vacc, s, t, d.dest, mac, st);
            break;
        case Op::VMAXbc: case Op::VMAXi: case Op::VMAX:
            r = ops::vmax(old, s, t, d.dest);
            break;
        case Op::VMINIbc: case Op::VMINIi: case Op::VMINI:
            r = ops::vmini(old, s, t, d.dest);
            break;
        case Op::VOPMSUB:
            r = ops::vopmsub(old, ctx->vacc, s, t, d.dest, mac, st);
            break;
        default:  // VOPMULA
            r = ops::vopmula(old, s, t, d.dest, mac, st);
            break;
        }
        if (to_acc) {
            ctx->vacc = r;
        } else {
            set_vf(ctx, d.fd, r);
        }
        return next();
    }
    // ft.dest <- f(fs), no flags.
    case Op::VITOF0:
    case Op::VITOF4:
    case Op::VITOF12:
    case Op::VITOF15: {
        const u32 sh = d.op == Op::VITOF0 ? 0u : d.op == Op::VITOF4 ? 4u : d.op == Op::VITOF12 ? 12u : 15u;
        set_vf(ctx, d.ft, ops::vitof(vf(ctx, d.ft), vf(ctx, d.fs), d.dest, sh));
        return next();
    }
    case Op::VFTOI0:
    case Op::VFTOI4:
    case Op::VFTOI12:
    case Op::VFTOI15: {
        const u32 sh = d.op == Op::VFTOI0 ? 0u : d.op == Op::VFTOI4 ? 4u : d.op == Op::VFTOI12 ? 12u : 15u;
        set_vf(ctx, d.ft, ops::vftoi(vf(ctx, d.ft), vf(ctx, d.fs), d.dest, sh));
        return next();
    }
    case Op::VABS:
        set_vf(ctx, d.ft, ops::vabs(vf(ctx, d.ft), vf(ctx, d.fs), d.dest));
        return next();
    case Op::VMOVE:
        set_vf(ctx, d.ft, ops::vmerge(vf(ctx, d.ft), vf(ctx, d.fs), d.dest));
        return next();
    case Op::VMR32:
        set_vf(ctx, d.ft, ops::vmr32(vf(ctx, d.ft), vf(ctx, d.fs), d.dest));
        return next();
    case Op::VCLIP:
        ctx->vi[ops::kViClip] = ops::vclip(ctx->vi[ops::kViClip], vf(ctx, d.fs), vf(ctx, d.ft).w[3]);
        return next();
    case Op::VNOP:
    case Op::VWAITQ:  // Q is complete at once in macro mode (r5900_ops.h)
        return next();
    // VU0 data memory with post-increment / pre-decrement (vi0 is never modified).
    case Op::VLQI:
        set_vf(ctx, d.ft, ops::vmerge(vf(ctx, d.ft), ops::vu0_load(ctx->vu0_mem, vi(ctx, d.fs)), d.dest));
        set_vi(ctx, d.fs, ops::vi_inc(vi(ctx, d.fs)));
        return next();
    case Op::VLQD:
        set_vi(ctx, d.fs, ops::vi_dec(vi(ctx, d.fs)));
        set_vf(ctx, d.ft, ops::vmerge(vf(ctx, d.ft), ops::vu0_load(ctx->vu0_mem, vi(ctx, d.fs)), d.dest));
        return next();
    case Op::VSQI:
        ops::vu0_store(ctx->vu0_mem, vi(ctx, d.ft), vf(ctx, d.fs), d.dest);
        set_vi(ctx, d.ft, ops::vi_inc(vi(ctx, d.ft)));
        return next();
    case Op::VSQD:
        set_vi(ctx, d.ft, ops::vi_dec(vi(ctx, d.ft)));
        ops::vu0_store(ctx->vu0_mem, vi(ctx, d.ft), vf(ctx, d.fs), d.dest);
        return next();
    case Op::VILWR:
        set_vi(ctx, d.ft, ops::vilwr(ctx->vu0_mem, vi(ctx, d.fs), d.dest));
        return next();
    case Op::VISWR:
        ops::viswr(ctx->vu0_mem, vi(ctx, d.fs), vi(ctx, d.ft), d.dest);
        return next();
    // FDIV: Q written at once.
    case Op::VDIV:
        ctx->vi[ops::kViQ] = ops::vdiv(vf(ctx, d.fs).w[d.fsf], vf(ctx, d.ft).w[d.ftf], ctx->vi[ops::kViStatus]);
        return next();
    case Op::VSQRT:
        ctx->vi[ops::kViQ] = ops::vsqrt(vf(ctx, d.ft).w[d.ftf], ctx->vi[ops::kViStatus]);
        return next();
    case Op::VRSQRT:
        ctx->vi[ops::kViQ] = ops::vrsqrt(vf(ctx, d.fs).w[d.fsf], vf(ctx, d.ft).w[d.ftf], ctx->vi[ops::kViStatus]);
        return next();
    case Op::VMTIR:
        set_vi(ctx, d.ft, ops::vmtir(vf(ctx, d.fs).w[d.fsf]));
        return next();
    case Op::VMFIR:
        set_vf(ctx, d.ft, ops::vmfir(vf(ctx, d.ft), vi(ctx, d.fs), d.dest));
        return next();
    // R register.
    case Op::VRNEXT:
        ctx->vi[ops::kViR] = ops::vrnext(ctx->vi[ops::kViR]);
        set_vf(ctx, d.ft, ops::vrget(vf(ctx, d.ft), ctx->vi[ops::kViR], d.dest));
        return next();
    case Op::VRGET:
        set_vf(ctx, d.ft, ops::vrget(vf(ctx, d.ft), ctx->vi[ops::kViR], d.dest));
        return next();
    case Op::VRINIT:
        ctx->vi[ops::kViR] = ops::vrinit(vf(ctx, d.fs).w[d.fsf]);
        return next();
    case Op::VRXOR:
        ctx->vi[ops::kViR] = ops::vrxor(ctx->vi[ops::kViR], vf(ctx, d.fs).w[d.fsf]);
        return next();
    // Integer unit: id = fd, is = fs, it = ft (VIADDI: it = ft, is = fs, imm5).
    case Op::VIADD:
        set_vi(ctx, d.fd, ops::viadd(vi(ctx, d.fs), vi(ctx, d.ft)));
        return next();
    case Op::VISUB:
        set_vi(ctx, d.fd, ops::visub(vi(ctx, d.fs), vi(ctx, d.ft)));
        return next();
    case Op::VIAND:
        set_vi(ctx, d.fd, ops::viand(vi(ctx, d.fs), vi(ctx, d.ft)));
        return next();
    case Op::VIOR:
        set_vi(ctx, d.fd, ops::vior(vi(ctx, d.fs), vi(ctx, d.ft)));
        return next();
    case Op::VIADDI:
        set_vi(ctx, d.ft, ops::viaddi(vi(ctx, d.fs), imm));
        return next();
    // Micro-program start: VU0 micro mode is M5. Stop loudly, never skip.
    case Op::VCALLMS:
    case Op::VCALLMSR: {
        const u32 addr = d.op == Op::VCALLMS ? u32(imm) * 8u : ctx->vi[ops::kViCmsar0] * 8u;
        std::fprintf(stderr, "interp: %s at pc=0x%08x starts a VU0 micro program at 0x%04x: VU0 micro mode not implemented (M5)\n",
                     recomp::r5900::mnemonic(d.op), pc, addr);
        stop(ctx, kExitUnimplemented);
        return next();
    }

    // ------------------------------------------------------------------------- COP0
    case Op::MFC0:
        set32(ctx, rt, cop0_read(ctx, d.word));
        return next();
    case Op::MTC0:
        cop0_write(ctx, d.word, r32(ctx, rt));
        return next();
    case Op::EI:
        ops::cop0_ei(ctx);  // EIE, and a pending interrupt is re-examined at the next safe point
        return next();
    case Op::DI:
        ctx->cop0_status &= ~kStatusEie;
        return next();
    case Op::ERET:
        if (!g_logged_eret) {
            g_logged_eret = true;
            std::fprintf(stderr, "interp: eret at pc=0x%08x -> epc 0x%08x (EPC/EXL only)\n", pc,
                         ctx->cop0_epc);
        }
        ctx->cop0_status &= ~kStatusExl;
        ctx->next_event = 0;  // Status changed: re-examine pending interrupts
        return taken(ctx->cop0_epc);
    case Op::TLBR:
    case Op::TLBWI:
    case Op::TLBWR:
    case Op::TLBP:
        // No TLB model: the runtime maps the flat KUSEG/KSEG aliases directly (recomp/mem.h).
        if (!g_logged_tlb) {
            g_logged_tlb = true;
            std::fprintf(stderr, "interp: %s at pc=0x%08x ignored (no TLB model)\n",
                         recomp::r5900::mnemonic(d.op), pc);
        }
        return next();

    default:
        // Every row of the table is either handled above or belongs to a group rejected at the
        // top of this function. Reaching here means the table grew without this file.
        unimplemented(ctx, d, pc);
        return next();
    }
}

/// Instruction fetch. Only RAM and the scratchpad hold code; a pc anywhere else (or unaligned)
/// is a fetch fault that stops the guest with exit code 254.
bool fetch(Ctx* ctx, u32 pc, u32* word) {
    if (pc & 3u) {
        std::fprintf(stderr, "interp: misaligned instruction fetch at pc=0x%08x\n", pc);
        stop(ctx, kExitFetchFault);
        return false;
    }
    const u8* p = recomp::rt::mem_host_ptr(ctx, pc, 4);
    if (!p) {
        std::fprintf(stderr, "interp: instruction fetch from unmapped pc=0x%08x\n", pc);
        stop(ctx, kExitFetchFault);
        return false;
    }
    std::memcpy(word, p, sizeof *word);
    return true;
}

/// Branch in a delay slot (M1.14). Two ways a taken branch S sitting in the delay slot of an
/// earlier branch O continues, derived from real-hardware recordings (ps2autotests, the
/// `.expected` files are the truth; the drivers are cpu/ee/branchdelay.cpp and
/// cpu/ee_fpu/branchdelay.cpp). Each driver runs four always-taken branches back to back, each
/// in the previous one's slot, then a nop; target N sets result = N:
///
///     P+0  O   = b?  target1          row  driver                     hardware result
///     P+4  S1  = b?  target2          (1)  beq   $t0,$t0 x4           2  (ee/branchdelay)
///     P+8  S2  = b?  target3          (2)  bc1t  x4 (C=1)             4  (ee_fpu/branchdelay)
///     P+12 S3  = b?  target4          (3)  bc1tl x4 (C=1)             2  (ee_fpu/branchdelay)
///     P+16 nop
///
/// * Chain (rows 1 and 3): S runs in O's slot and becomes the pending branch; the instruction
///   O transfers to (target1) runs as S's delay slot, then control goes to S's target (target2).
///   This is the classic two-register (pc, next pc) pipeline: every taken branch redirects the
///   fetch after the NEXT instruction. result = 1 then 2 -> 2. S2/S3 never run.
/// * Override (row 2, a non-likely BC1F/BC1T in the slot): S cancels O's pending transfer and
///   behaves as an ordinary branch at its own pc: its slot is S.pc + 4. S1 overrides O, S2 (in
///   S1's slot) overrides S1, S3 overrides S2, the nop is S3's slot -> target4 -> result 4.
///
/// Row 2 vs row 3 shows the kind of the slot branch decides (BC1T vs BC1TL, same outer kind),
/// so the class is keyed on the slot instruction: non-likely BC1F/BC1T override, every other
/// branch or jump chains. Not covered by any recording, hence assumptions (DECISIONS #15):
/// mixed pairs (e.g. a bc1t in a beq's slot) follow the slot instruction's class; a slot branch
/// that is NOT taken has no effect of its own (the outer transfer stands; a not-taken likely
/// annuls its own slot, i.e. skips the instruction the outer transfer lands on); BC0x/BC2x
/// chain; links are written as usual (S.pc + 8).
bool slot_branch_overrides(const Decoded& s) {
    return s.op == Op::BC1F || s.op == Op::BC1T;
}

/// A chain of branches each in the previous one's slot that never reaches a plain instruction
/// is a guest that loops inside one unit; it is stopped after this many links.
constexpr int kMaxSlotChain = 4096;

/// One unit: a plain instruction, or a branch/jump together with its delay slot (and, when the
/// slot holds another taken branch, that branch's slot too, and so on: see above).
void step(Ctx* ctx) {
    const u32 pc0 = ctx->pc;
    u32 word;
    if (!fetch(ctx, pc0, &word)) return;
    const Decoded d = recomp::r5900::decode(word);
    ctx->cycles += d.cycles;
    const Exec e = exec(ctx, d, pc0);

    if (!d.has_delay_slot) {
        ctx->pc = e.flow == Flow::Taken ? e.target : pc0 + 4u;
        return;
    }
    if (ctx->exited) {  // a branch that stops the guest: pc names the branch, never its slot
        ctx->pc = pc0;
        return;
    }
    if (e.flow == Flow::Annul) {  // branch-likely not taken: the slot never executes
        ctx->pc = pc0 + 8u;
        return;
    }

    // Pipeline state: `slot` runs next, then control goes to `after`.
    u32 slot = pc0 + 4u;
    u32 after = e.flow == Flow::Taken ? e.target : pc0 + 8u;
    for (int links = 0;; ++links) {
        if (links == kMaxSlotChain) {
            std::fprintf(stderr, "interp: %d chained branches in delay slots from pc=0x%08x, stopping\n",
                         kMaxSlotChain, pc0);
            ctx->pc = slot;
            stop(ctx, kExitUnimplemented);
            return;
        }
        u32 slot_word;
        if (!fetch(ctx, slot, &slot_word)) return;
        const Decoded s = recomp::r5900::decode(slot_word);
        ctx->cycles += s.cycles;
        const Exec se = exec(ctx, s, slot);
        if (!s.has_delay_slot || ctx->exited) {
            // A plain slot (the usual case). SYSCALL/ERET redirections in a slot are ignored.
            ctx->pc = after;
            return;
        }
        if (!g_logged_branch_in_slot) {
            g_logged_branch_in_slot = true;
            std::fprintf(stderr, "interp: branch %s in a delay slot at pc=0x%08x (hardware rule, see step())\n",
                         recomp::r5900::mnemonic(s.op), slot);
        }
        if (se.flow == Flow::Next) {  // not taken: no effect of its own
            ctx->pc = after;
            return;
        }
        if (se.flow == Flow::Annul) {  // likely, not taken: annuls its own slot (= `after`)
            ctx->pc = after + 4u;
            return;
        }
        if (slot_branch_overrides(s)) {
            slot = slot + 4u;  // own slot; the outer transfer is cancelled
        } else {
            slot = after;  // chain: the outer target runs as this branch's slot
        }
        after = se.target;
    }
}

}  // namespace

void interp_step(Ctx* ctx) {
    if (ctx->exited) return;
    step(ctx);
}

u64 interp_run(Ctx* ctx, u64 max_steps) {
    u64 n = 0;
    while (!ctx->exited && n < max_steps) {
        if (ctx->cycles >= ctx->next_event) {  // safe point between units (ps2/events.h)
            events_service(ctx);
            if (ctx->exited) break;
        }
        step(ctx);
        ++n;
    }
    return n;
}

void interp_run_until_known(Ctx* ctx, const EntryTable& table, bool translate) {
    while (!ctx->exited) {
        if (ctx->cycles >= ctx->next_event) {  // safe point between units (ps2/events.h)
            events_service(ctx);
            if (ctx->exited) return;
        }
        if (translate && lookup(table, ctx->pc) != nullptr) return;
        step(ctx);
    }
}

}  // namespace ps2
