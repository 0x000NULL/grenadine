// Stage 4: emit. See emit.h for the outputs and the generated-code contract.
//
// Per-instruction rules (mirroring platforms/ps2/src/interp.cpp case by case; the arithmetic is
// the shared ps2::ops helpers, so only *which* helper is called and *where* the result goes is
// decided here):
//   * 32-bit ALU results: ops::add32/sub32/lui/sll32/... (sign-extended) into gpr[n].d[0];
//     64-bit results (logic, SLT family, DADD family, DSLL family, MFHI/MFLO, links) directly.
//   * gpr[0]: reads render as the literal 0, writes are dropped; a load into $zero still performs
//     the memory read (MMIO side effects), like the interpreter.
//   * MULT family: LO/HI of the lane, then the LO copy into rd. DIV family: LO/HI only.
//   * MMI: whole u128 operands (`ctx->gpr[n]`) into the ps2::ops lane helpers, whole u128
//     results assigned to `ctx->gpr[rd]`; the parallel multiplies/divides assign ctx->lo and
//     ctx->hi whole from the helper's struct. Same helper, same operand order as interp.cpp.
//   * Loads/stores: effective address = low 32 bits of base + sign-extended offset; the
//     unaligned family reads the aligned word/doubleword and merges with ops::*_merge.
//   * Every rt::mem_* call gets a last argument: the block's cycles up to and including the
//     instruction, so an MMIO access sees the interpreter's cycle (rt::MmioClock; DECISIONS #61).
//     BC0x passes the same to ps2::dmac::cpcond0.
//   * Every store is followed by `if (ctx->exited || <event due>)` -> account cycles, set pc to
//     what the interpreter would have left there and return. (The debug exit port is a store; hello's
//     crt0 spins forever after it, so the check is what ends the process.)
//   * COP0: MFC0/MTC0 (incl. the performance-counter forms MFPS/MFPC/MTPS/MTPC) call
//     ops::cop0_mfc0 / ops::cop0_mtc0 with the instruction word and the block's cycles so far
//     (the interpreter calls the same two functions); EI is ops::cop0_ei, DI clears Status.EIE.
//     Unmodelled COP0 registers (ops::cop0_modelled: PRId and the reserved numbers) and the TLB
//     ops hand over to the interpreter (which logs them once). BC0x test CPCOND0 through
//     ps2::dmac::cpcond0 like the interpreter (M3.6c; libdma's dma_wait_fast spins on it).
//   * COP1 (M1.5) and COP2 macro mode (M1.7): the ps2::ops COP1/COP2 helpers, flags passed by
//     reference (ctx->fcr31; ctx->vi[17]/[16] for VU0 MAC/status). VF0 renders as ops::kVf0,
//     writes to vf0/vi0 are dropped. VCALLMS/VCALLMSR and CTC2 to CMSAR1/FBRST hand over.
//   * Every block starts with RECOMP_BLOCK_GUARD(ctx, cycles, start): if an event falls due
//     inside the block, the interpreter runs it instead, and after every store, EI and MTC0 the
//     same test (against the block's span, since the write may have scheduled an event inside the
//     rest of the block) leaves for the dispatcher at the next instruction, so events are serviced
//     at the instruction the interpreter services them at (M4.5, DECISIONS #61, #68).
//   * Back-edges (a goto to a block at or before the current one) poll the virtual clock first:
//     RECOMP_POLL returns to the dispatcher at the loop head once ctx->cycles >= ctx->next_event
//     (M2.2, ps2/events.h). Every other exit already returns to the dispatcher.
//   * Hand-over = RECOMP_BLOCK_CYCLES for what this block executed natively, then
//     RECOMP_REQUEST_INTERP (sets Ctx::handover) and RECOMP_RETURN_TO that pc, so the
//     dispatcher interprets at least that instruction before it looks up translated code again
//     (the hand-over pc may itself be a block start of this function; M1.13, DECISIONS #15).
//     The interpreter then runs until it reaches a table entry, and every block start is one.
//   * The entry switch's `default:` (entered at a pc that is no block start: only a dispatch
//     table bug gets there) is RECOMP_BAD_ENTRY, which reports and stops the guest (exit 246).
#include "emit/emit.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <system_error>
#include <vector>

#include "lift/r5900/decode.h"
#include "ps2/r5900_ops.h"
#include "recomp/abi.h"

namespace recomp::emit {
namespace {

using ir::IrBlock;
using ir::IrFunction;
using ir::IrInst;
using ir::Term;
using r5900::Decoded;
using r5900::Form;
using r5900::Group;
using r5900::Op;

// printf into a std::string (no iostreams, no exceptions).
std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    const int n = std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    if (n < 0) return {};
    const std::size_t len = static_cast<std::size_t>(n) < sizeof buf ? static_cast<std::size_t>(n) : sizeof buf - 1;
    return std::string(buf, len);
}

std::string hex32(u32 v) { return fmt("0x%08x", v); }

// ------------------------------------------------------------------- operand rendering (C++)

/// Low 64 bits of a GPR as an rvalue.
std::string r64(u8 n) { return n == 0 ? std::string("0ull") : fmt("ctx->gpr[%u].d[0]", unsigned(n)); }
/// Low 32 bits of a GPR.
std::string r32(u8 n) { return n == 0 ? std::string("0u") : fmt("u32(ctx->gpr[%u].d[0])", unsigned(n)); }
/// Low 64 bits of a GPR as a signed value.
std::string rs64(u8 n) { return "s64(" + r64(n) + ")"; }
/// A whole 128-bit GPR (MMI operand). gpr[0] is never written, so reading it is the literal
/// zero quadword and needs no special case.
std::string r128(u8 n) { return fmt("ctx->gpr[%u]", unsigned(n)); }

/// A COP1 register (raw bits, u32). $f0 is an ordinary register.
std::string fpr(u8 n) { return fmt("ctx->fpr[%u]", unsigned(n)); }
/// A VU0 vector register (COP2 macro mode). VF0 is the constant ops::kVf0, never the storage.
std::string vf(u8 n) { return n == 0 ? std::string("ops::kVf0") : fmt("ctx->vf[%u]", unsigned(n)); }
/// A VU0 integer register (4-bit number from a 5-bit field). VI0 reads as 0.
std::string vi(u8 n) { return (n & 15u) == 0 ? std::string("0u") : fmt("ctx->vi[%u]", unsigned(n & 15u)); }

/// Sign-extended 16-bit immediate as a u32 / u64 literal.
std::string imm_u32(s32 imm) { return imm < 0 ? fmt("u32(%d)", int(imm)) : fmt("%du", int(imm)); }
std::string imm_u64(s32 imm) { return imm < 0 ? fmt("u64(%d)", int(imm)) : fmt("%dull", int(imm)); }
/// Zero-extended 16-bit immediate (ANDI/ORI/XORI: the decoder already zero-extends).
std::string uimm_u64(s32 imm) { return fmt("0x%xull", unsigned(imm) & 0xFFFFu); }

// ------------------------------------------------------------- operand rendering (comments)

const char* const kGprNames[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                                   "t3",   "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                                   "s6",   "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

std::string gpr(u8 n) { return fmt("$%s", kGprNames[n & 31]); }

/// Assembler-style operands for the comment line. Only the integer forms the emitter translates
/// are spelled out; coprocessor forms (which always hand over) show the raw fields.
std::string operands(u32 pc, const Decoded& d) {
    switch (d.form) {
    case Form::None:
        return {};
    case Form::RdRsRt:
        return gpr(d.rd) + ", " + gpr(d.rs) + ", " + gpr(d.rt);
    case Form::RdRtRs:
        return gpr(d.rd) + ", " + gpr(d.rt) + ", " + gpr(d.rs);
    case Form::RdRtSa:
        return gpr(d.rd) + ", " + gpr(d.rt) + fmt(", %u", unsigned(d.sa));
    case Form::RdRs:
        return gpr(d.rd) + ", " + gpr(d.rs);
    case Form::RdRt:
        return gpr(d.rd) + ", " + gpr(d.rt);
    case Form::Rd:
        return gpr(d.rd);
    case Form::Rs:
        return gpr(d.rs);
    case Form::RsRt:
        return gpr(d.rs) + ", " + gpr(d.rt);
    case Form::RtRsImm:
        return gpr(d.rt) + ", " + gpr(d.rs) + fmt(", %d", int(d.imm));
    case Form::RtRsUImm:
        return gpr(d.rt) + ", " + gpr(d.rs) + fmt(", 0x%x", unsigned(d.imm) & 0xFFFFu);
    case Form::RtImm:
        return gpr(d.rt) + fmt(", 0x%x", unsigned(d.imm) & 0xFFFFu);
    case Form::RsRtOff:
        return gpr(d.rs) + ", " + gpr(d.rt) + ", " + hex32(r5900::branch_target(pc, d));
    case Form::RsOff:
        return gpr(d.rs) + ", " + hex32(r5900::branch_target(pc, d));
    case Form::Off:
    case Form::Target26:
        return hex32(r5900::branch_target(pc, d));
    case Form::RtBaseOff:
        return gpr(d.rt) + fmt(", %d(", int(d.imm)) + gpr(d.rs) + ")";
    case Form::HintBaseOff:
        return fmt("0x%x, %d(", unsigned(d.rt), int(d.imm)) + gpr(d.rs) + ")";
    case Form::RsRtCode:
        return gpr(d.rs) + ", " + gpr(d.rt) + fmt(", 0x%x", unsigned(d.code));
    case Form::RsImm:
        return gpr(d.rs) + fmt(", %d", int(d.imm));
    case Form::Code20:
        return fmt("0x%x", unsigned(d.code));
    case Form::RtCop:
        return gpr(d.rt) + fmt(", $%u", unsigned(d.rd));
    case Form::FtBaseOff:
        return fmt(d.group == Group::Cop1 ? "$f%u, %d(" : "$vf%u, %d(", unsigned(d.ft), int(d.imm)) + gpr(d.rs) + ")";
    case Form::RtFs:
        return gpr(d.rt) + fmt(", $%s%u", d.op == Op::CFC1 || d.op == Op::CTC1 ? "" : "f", unsigned(d.fs));
    case Form::FdFsFt:
        return fmt("$f%u, $f%u, $f%u", unsigned(d.fd), unsigned(d.fs), unsigned(d.ft));
    case Form::FdFs:
        return fmt("$f%u, $f%u", unsigned(d.fd), unsigned(d.fs));
    case Form::FdFt:
        return fmt("$f%u, $f%u", unsigned(d.fd), unsigned(d.ft));
    case Form::FsFt:
        return fmt("$f%u, $f%u", unsigned(d.fs), unsigned(d.ft));
    default:
        return fmt("rs=%u rt=%u rd=%u sa=%u", unsigned(d.rs), unsigned(d.rt), unsigned(d.rd), unsigned(d.sa));
    }
}

std::string disasm(const IrInst& i) {
    std::string s = fmt("0x%08x: %08x  ", i.pc, i.word);
    if (r5900::is_nop(i.word)) {
        s += "nop";
    } else {
        s += r5900::mnemonic(i.d.op);
        const std::string ops = operands(i.pc, i.d);
        if (!ops.empty()) s += " " + ops;
    }
    if (i.in_delay_slot) s += "  ; delay slot";
    return s;
}

// ------------------------------------------------------------------------ one function's TU

class FunctionEmitter {
public:
    explicit FunctionEmitter(const IrFunction& fn) : fn_(fn) {
        for (const IrBlock& b : fn.blocks) starts_.push_back(b.start);
        std::sort(starts_.begin(), starts_.end());
    }

    std::string run() {
        out_.clear();
        const std::string sym = function_symbol(fn_.entry);
        out_ += fmt("// Generated by recomp (stage 4 emit): function %s, 0x%08x..0x%08x, %u blocks, %u cycles.\n",
                    fn_.name.c_str(), fn_.entry, fn_.end, unsigned(fn_.blocks.size()), fn_.cycle_estimate);
        out_ += "// Do not edit: regenerate with `recomp emit`.\n";
        // No pending-less memory helpers in generated code (recomp/mem.h; review N3, DECISIONS #68).
        out_ += "#define RECOMP_GENERATED_TU 1\n";
        out_ += "#include \"recomp/gen_support.h\"\n";
        // Only where used, so the other TUs' text (and objects) stay as they were.
        const auto bc0 = [](const IrInst& i) {
            return i.d.op == Op::BC0F || i.d.op == Op::BC0T || i.d.op == Op::BC0FL || i.d.op == Op::BC0TL;
        };
        if (std::any_of(fn_.blocks.begin(), fn_.blocks.end(),
                        [&](const IrBlock& b) { return std::any_of(b.insts.begin(), b.insts.end(), bc0); })) {
            out_ += "#include \"ps2/dmac.h\"  // BC0x: CPCOND0\n";
        }
        out_ += "\n";
        out_ += "namespace ops = ps2::ops;\n";
        out_ += "namespace rt = recomp::rt;\n";
        out_ += "using recomp::s32;\nusing recomp::s64;\nusing recomp::u16;\nusing recomp::u32;\nusing recomp::u64;\nusing recomp::u8;\n\n";
        out_ += "extern \"C\" void " + sym + "(rt::Ctx* ctx) {\n";
        out_ += "    // Entered at any block start of this function (every one is a dispatch-table entry).\n";
        out_ += "    switch (ctx->pc) {\n";
        for (const IrBlock& b : fn_.blocks) {
            out_ += fmt("    case 0x%08xu: goto B_%08x;\n", b.start, b.start);
        }
        out_ += fmt("    default: RECOMP_BAD_ENTRY(ctx, 0x%08xu);  // not a block start: table bug, stop loudly\n", fn_.entry);
        out_ += "    }\n";
        for (const IrBlock& b : fn_.blocks) emit_block(b);
        out_ += "}\n";
        return out_;
    }

private:
    const IrFunction& fn_;
    std::vector<u32> starts_;
    std::string out_;
    int indent_ = 0;

    bool is_block_start(u32 addr) const { return std::binary_search(starts_.begin(), starts_.end(), addr); }

    void line(const std::string& s) {
        out_.append(static_cast<std::size_t>(indent_) * 4, ' ');
        out_ += s;
        out_ += '\n';
    }
    void open() {
        line("{");
        ++indent_;
    }
    void close() {
        --indent_;
        line("}");
    }

    /// Writes gpr[n] (dropped for $zero).
    void set_gpr(u8 n, const std::string& expr) {
        if (n == 0) {
            line("// write to $zero dropped");
            return;
        }
        line(fmt("ctx->gpr[%u].d[0] = ", unsigned(n)) + expr + ";");
    }
    /// Writes all 128 bits of gpr[n] (MMI results; dropped for $zero).
    void set_gpr128(u8 n, const std::string& expr) {
        if (n == 0) {
            line("// write to $zero dropped");
            return;
        }
        line(fmt("ctx->gpr[%u] = ", unsigned(n)) + expr + ";");
    }
    /// A parallel-multiply result: HI/LO whole, then rd.
    void set_mulhilo128(u8 rd, const std::string& call) {
        open();
        line("const ops::MulHiLo128 m = " + call + ";");
        line("ctx->lo = m.lo;");
        line("ctx->hi = m.hi;");
        set_gpr128(rd, "m.rd");
        close();
    }
    /// A parallel-divide / PMTHL result: HI/LO whole.
    void set_hilo128(const std::string& call) {
        open();
        line("const ops::HiLo128 m = " + call + ";");
        line("ctx->lo = m.lo;");
        line("ctx->hi = m.hi;");
        close();
    }

    /// The trailing `pending` argument of an rt::mem_* call (recomp/mem.h, rt::MmioClock).
    static std::string mem_at(u32 cyc_after) { return fmt(", %uu", cyc_after); }

    void cycles(u32 n) {
        if (n != 0) line(fmt("RECOMP_BLOCK_CYCLES(ctx, %uu);", n));
    }

    /// goto when `addr` starts a block of this function, else back to the dispatcher. A goto to
    /// a block at or before the current one (a back-edge: the only way translated code can loop
    /// without returning to the dispatcher) first polls the virtual clock (RECOMP_POLL; M2.2).
    void transfer(u32 addr) {
        if (is_block_start(addr)) {
            if (addr <= cur_block_) line(fmt("RECOMP_POLL(ctx, 0x%08xu);", addr));
            line(fmt("goto B_%08x;", addr));
        } else {
            line(fmt("RECOMP_RETURN_TO(ctx, 0x%08xu);", addr));
        }
    }

    /// Hand the interpreter control at `pc` after `cyc` natively executed cycles.
    void handover(u32 pc, u32 cyc, const char* why) {
        line(fmt("// hand over to the interpreter: %s", why));
        cycles(cyc);
        line("RECOMP_REQUEST_INTERP(ctx);");
        line(fmt("RECOMP_RETURN_TO(ctx, 0x%08xu);", pc));
    }

    /// A branch-likely at `pc` (the second-to-last instruction of `b`) whose delay slot this
    /// emitter does not translate, e.g. gcc's divide-by-zero guard `beql $div, $zero, +8; break
    /// 7`. The slot runs only when the branch is taken, so the not-taken path (the common one)
    /// stays native and only the taken path hands the pair over at the branch pc, where the
    /// interpreter evaluates the condition again (it only reads registers) and writes the link
    /// itself (M1.9: every guarded division used to hand over). Emits nothing and returns false
    /// when `pc` is not such a pair.
    bool likely_slot_guard(const IrBlock& b, u32 pc, u32 cyc, const char* why, bool show_branch) {
        if (!b.has_delay_slot || b.insts.size() < 2) return false;
        const IrInst& t = b.insts[b.insts.size() - 2];
        if (t.pc != pc || t.d.group != Group::BranchLikely) return false;
        if (show_branch) line("// " + disasm(t));
        line("// " + disasm(b.insts.back()));
        open();
        line("const bool cond = " + branch_cond(t.d, cyc + t.d.cycles) + ";");
        line("if (cond) {");
        ++indent_;
        handover(t.pc, cyc, why);
        --indent_;
        line("}");
        line("// not taken: the delay slot is annulled");
        if (t.d.op == Op::BLTZALL || t.d.op == Op::BGEZALL) set_gpr(31, link_literal(t.pc));
        cycles(cyc + t.d.cycles);
        transfer(t.pc + 8u);
        close();
        return true;
    }

    /// After a store, EI or MTC0: the write may have hit the debug exit port, or lowered
    /// ctx->next_event (a device write that schedules an event, e.g. a DMAC kick or a timer
    /// COMP/MODE write; a Status write that unmasks a pending interrupt). The block guard only
    /// vouched for the next_event seen at block entry, so the check is the guard's own test
    /// against the block's span: if the event now falls due before the block's longest path ends,
    /// leave for the dispatcher at the next instruction. An event already due is serviced there
    /// at once; a later one sends the rest of the block to the interpreter (no table entry at pc+4,
    /// or that entry's own guard), which checks the clock between units and services it at the
    /// same instruction as a --no-translate run (DECISIONS #61, #68; review S1). The guard admitted
    /// `ctx->cycles + span <= next_event`, so the test is true only after a write moved it.
    void exit_check(u32 cyc_after, const std::string& next_expr) {
        line(fmt("if (ctx->exited || ctx->cycles + %uu > ctx->next_event) {", span_));
        ++indent_;
        cycles(cyc_after);
        line("RECOMP_RETURN_TO(ctx, " + next_expr + ");");
        --indent_;
        line("}");
    }

    // ------------------------------------------------------------------ COP0 model

    /// True when emit_plain would hand `d` over to the interpreter instead of translating it.
    /// A delay slot holding such an instruction makes the whole branch/slot pair hand over at
    /// the branch pc (the interpreter cannot resume inside a delay slot).
    static bool hands_over(const Decoded& d) {
        switch (d.group) {
        case Group::Invalid:
            return true;
        default:
            break;
        }
        switch (d.op) {
        case Op::VCALLMS:
        case Op::VCALLMSR:
            return true;
        case Op::CTC2:
            return ctc2_hands_over(d);
        case Op::MFC0:
        case Op::MTC0:
            return !ps2::ops::cop0_modelled(d.rd);
        case Op::TLBR:
        case Op::TLBWI:
        case Op::TLBWR:
        case Op::TLBP:
        case Op::ERET:
            return true;
        default:
            return false;
        }
    }

    /// CTC2 to CMSAR1 (starts VU1) or FBRST (VU reset): the interpreter stores/ignores the value
    /// and logs that the side effect is not modelled, so translated code hands these over.
    static bool ctc2_hands_over(const Decoded& d) {
        return d.op == Op::CTC2 && (d.fs == ps2::ops::kViCmsar1 || d.fs == ps2::ops::kViFbrst);
    }

    // ------------------------------------------------------------------ conditions

    /// `pending` = the block's cycles up to and including the branch (BC0x reads the DMAC at
    /// the interpreter's cycle, like the memory helpers; DECISIONS #61).
    static std::string branch_cond(const Decoded& d, u32 pending) {
        switch (d.op) {
        case Op::BEQ:
        case Op::BEQL:
            return d.rs == d.rt ? "true" : r64(d.rs) + " == " + r64(d.rt);
        case Op::BNE:
        case Op::BNEL:
            return d.rs == d.rt ? "false" : r64(d.rs) + " != " + r64(d.rt);
        case Op::BLEZ:
        case Op::BLEZL:
            return d.rs == 0 ? "true" : rs64(d.rs) + " <= 0";
        case Op::BGTZ:
        case Op::BGTZL:
            return d.rs == 0 ? "false" : rs64(d.rs) + " > 0";
        case Op::BLTZ:
        case Op::BLTZL:
        case Op::BLTZAL:
        case Op::BLTZALL:
            return d.rs == 0 ? "false" : rs64(d.rs) + " < 0";
        case Op::BGEZ:
        case Op::BGEZL:
        case Op::BGEZAL:
        case Op::BGEZALL:
            return d.rs == 0 ? "true" : rs64(d.rs) + " >= 0";
        case Op::BC1F:
        case Op::BC1FL:
            return "!ops::fpu_cond(ctx->fcr31)";
        case Op::BC1T:
        case Op::BC1TL:
            return "ops::fpu_cond(ctx->fcr31)";
        case Op::BC0F:
        case Op::BC0FL:
            return fmt("!ps2::dmac::cpcond0(ctx, %uu)", pending);
        case Op::BC0T:
        case Op::BC0TL:
            return fmt("ps2::dmac::cpcond0(ctx, %uu)", pending);
        case Op::BC2F:
        case Op::BC2FL:
            return "!ops::vu0_busy(ctx->vi[29])";
        case Op::BC2T:
        case Op::BC2TL:
            return "ops::vu0_busy(ctx->vi[29])";
        default:
            return "false";
        }
    }

    static std::string trap_cond(const Decoded& d) {
        const s32 imm = d.imm;
        const bool same = d.rs == d.rt;
        switch (d.op) {
        case Op::TGE:
            return same ? "true" : rs64(d.rs) + " >= " + rs64(d.rt);
        case Op::TGEU:  // rt = $zero: unsigned >= 0, always true (no -Wtype-limits tautology)
            return same || d.rt == 0 ? "true" : r64(d.rs) + " >= " + r64(d.rt);
        case Op::TLT:
            return same ? "false" : rs64(d.rs) + " < " + rs64(d.rt);
        case Op::TLTU:  // rt = $zero: unsigned < 0, always false
            return same || d.rt == 0 ? "false" : r64(d.rs) + " < " + r64(d.rt);
        case Op::TEQ:
            return same ? "true" : r64(d.rs) + " == " + r64(d.rt);
        case Op::TNE:
            return same ? "false" : r64(d.rs) + " != " + r64(d.rt);
        case Op::TGEI:
            return d.rs == 0 ? (0 >= imm ? "true" : "false") : rs64(d.rs) + fmt(" >= %d", int(imm));
        // Unsigned against 0: always true / always false, folded here so the generated code has
        // no tautological comparison (-Wtype-limits in game.cmake's -Wextra; found by the fuzzer).
        case Op::TGEIU:
            if (imm == 0) return "true";
            return d.rs == 0 ? "false" : r64(d.rs) + " >= " + imm_u64(imm);
        case Op::TLTI:
            return d.rs == 0 ? (0 < imm ? "true" : "false") : rs64(d.rs) + fmt(" < %d", int(imm));
        case Op::TLTIU:
            if (imm == 0) return "false";
            return d.rs == 0 ? "true" : r64(d.rs) + " < " + imm_u64(imm);
        case Op::TEQI:
            return d.rs == 0 ? (imm == 0 ? "true" : "false") : rs64(d.rs) + fmt(" == %d", int(imm));
        case Op::TNEI:
            return d.rs == 0 ? (imm != 0 ? "true" : "false") : rs64(d.rs) + fmt(" != %d", int(imm));
        default:
            return "false";
        }
    }

    // ------------------------------------------------------------------ COP2 (VU0 macro)

    /// Writes vf[n] (vf0 is read-only: the value is computed for its flag effects and dropped).
    void set_vf(u8 n, const std::string& expr) {
        if (n == 0) {
            line("(void)" + expr + ";  // vf0 is read-only");
            return;
        }
        line(fmt("ctx->vf[%u] = ", unsigned(n)) + expr + ";");
    }
    /// Writes vi[n] (vi0 is read-only).
    void set_vi(u8 n, const std::string& expr) {
        if ((n & 15u) == 0) {
            line("// write to vi0 dropped");
            return;
        }
        line(fmt("ctx->vi[%u] = ", unsigned(n & 15u)) + expr + ";");
    }

    /// COP2 macro-mode instruction: the ps2::ops COP2 helpers the interpreter calls, same
    /// operands, same order (interp.cpp "COP2"). MAC = vi[17], status = vi[16], clip = vi[18],
    /// R = vi[20], I = vi[21], Q = vi[22], VPU-STAT = vi[29].
    bool emit_cop2(const IrInst& i, u32 cyc_before, u32 cyc_after, const std::string& next_expr) {
        const std::string at = mem_at(cyc_after);
        const Decoded& d = i.d;
        const std::string dest = fmt("%uu", unsigned(d.dest));
        const std::string flags = "ctx->vi[17], ctx->vi[16]";
        const std::string ea = "const u32 ea = " + r32(d.rs) + " + " + imm_u32(d.imm) + ";";
        switch (d.op) {
        case Op::QMFC2:
            set_gpr128(d.rt, vf(d.fs));
            return true;
        case Op::QMTC2:
            set_vf(d.fs, r128(d.rt));
            return true;
        case Op::CFC2:
            set_gpr(d.rt, fmt("ops::sext32(ops::cfc2(ctx->vi, %uu))", unsigned(d.fs)));
            return true;
        case Op::CTC2:
            if (ctc2_hands_over(d)) {
                handover(i.pc, cyc_before, "CTC2 to CMSAR1/FBRST (VU1 start / VU reset not modelled, logged by the interpreter)");
                return false;
            }
            line(fmt("ops::ctc2(ctx->vi, %uu, ", unsigned(d.fs)) + r32(d.rt) + ");");
            return true;
        case Op::LQC2:
            open();
            line(ea);
            set_vf(d.ft, "rt::mem_read128(ctx, ea" + at + ")");
            close();
            return true;
        case Op::SQC2:
            open();
            line(ea);
            line("rt::mem_write128(ctx, ea, " + vf(d.ft) + at + ");");
            exit_check(cyc_after, next_expr);
            close();
            return true;

        case Op::VADDbc: case Op::VSUBbc: case Op::VMULbc: case Op::VMADDbc: case Op::VMSUBbc: case Op::VMAXbc:
        case Op::VMINIbc: case Op::VADDq: case Op::VSUBq: case Op::VMULq: case Op::VMADDq: case Op::VMSUBq:
        case Op::VADDi: case Op::VSUBi: case Op::VMULi: case Op::VMADDi: case Op::VMSUBi: case Op::VMAXi:
        case Op::VMINIi: case Op::VADD: case Op::VSUB: case Op::VMUL: case Op::VMADD: case Op::VMSUB:
        case Op::VMAX: case Op::VMINI: case Op::VOPMSUB:
        case Op::VADDAbc: case Op::VSUBAbc: case Op::VMULAbc: case Op::VMADDAbc: case Op::VMSUBAbc:
        case Op::VADDAq: case Op::VSUBAq: case Op::VMULAq: case Op::VMADDAq: case Op::VMSUBAq:
        case Op::VADDAi: case Op::VSUBAi: case Op::VMULAi: case Op::VMADDAi: case Op::VMSUBAi:
        case Op::VADDA: case Op::VSUBA: case Op::VMULA: case Op::VMADDA: case Op::VMSUBA: case Op::VOPMULA: {
            std::string t;
            switch (d.op) {
            case Op::VADDq: case Op::VSUBq: case Op::VMULq: case Op::VMADDq: case Op::VMSUBq:
            case Op::VADDAq: case Op::VSUBAq: case Op::VMULAq: case Op::VMADDAq: case Op::VMSUBAq:
                t = "ops::vsplat(ctx->vi[22])";
                break;
            case Op::VADDi: case Op::VSUBi: case Op::VMULi: case Op::VMADDi: case Op::VMSUBi: case Op::VMAXi:
            case Op::VMINIi: case Op::VADDAi: case Op::VSUBAi: case Op::VMULAi: case Op::VMADDAi: case Op::VMSUBAi:
                t = "ops::vsplat(ctx->vi[21])";
                break;
            default:
                t = (d.form == Form::VFdFsFtBc || d.form == Form::VFsFtBc) ? fmt("ops::vbc(%s, %uu)", vf(d.ft).c_str(), unsigned(d.bc))
                                                                             : vf(d.ft);
                break;
            }
            const bool to_acc = d.form == Form::VFsFt || d.form == Form::VFsFtBc || d.form == Form::VFs;
            const std::string old = to_acc ? std::string("ctx->vacc") : vf(d.fd);
            const std::string s = vf(d.fs);
            std::string call;
            switch (d.op) {
            case Op::VADDbc: case Op::VADDq: case Op::VADDi: case Op::VADD:
            case Op::VADDAbc: case Op::VADDAq: case Op::VADDAi: case Op::VADDA:
                call = "ops::vadd(" + old + ", " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            case Op::VSUBbc: case Op::VSUBq: case Op::VSUBi: case Op::VSUB:
            case Op::VSUBAbc: case Op::VSUBAq: case Op::VSUBAi: case Op::VSUBA:
                call = "ops::vsub(" + old + ", " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            case Op::VMULbc: case Op::VMULq: case Op::VMULi: case Op::VMUL:
            case Op::VMULAbc: case Op::VMULAq: case Op::VMULAi: case Op::VMULA:
                call = "ops::vmul(" + old + ", " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            case Op::VMADDbc: case Op::VMADDq: case Op::VMADDi: case Op::VMADD:
            case Op::VMADDAbc: case Op::VMADDAq: case Op::VMADDAi: case Op::VMADDA:
                call = "ops::vmadd(" + old + ", ctx->vacc, " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            case Op::VMSUBbc: case Op::VMSUBq: case Op::VMSUBi: case Op::VMSUB:
            case Op::VMSUBAbc: case Op::VMSUBAq: case Op::VMSUBAi: case Op::VMSUBA:
                call = "ops::vmsub(" + old + ", ctx->vacc, " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            case Op::VMAXbc: case Op::VMAXi: case Op::VMAX:
                call = "ops::vmax(" + old + ", " + s + ", " + t + ", " + dest + ")";
                break;
            case Op::VMINIbc: case Op::VMINIi: case Op::VMINI:
                call = "ops::vmini(" + old + ", " + s + ", " + t + ", " + dest + ")";
                break;
            case Op::VOPMSUB:
                call = "ops::vopmsub(" + old + ", ctx->vacc, " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            default:  // VOPMULA
                call = "ops::vopmula(" + old + ", " + s + ", " + t + ", " + dest + ", " + flags + ")";
                break;
            }
            if (to_acc) {
                line("ctx->vacc = " + call + ";");
            } else {
                set_vf(d.fd, call);
            }
            return true;
        }
        case Op::VITOF0: case Op::VITOF4: case Op::VITOF12: case Op::VITOF15:
        case Op::VFTOI0: case Op::VFTOI4: case Op::VFTOI12: case Op::VFTOI15: {
            const bool itof = d.op == Op::VITOF0 || d.op == Op::VITOF4 || d.op == Op::VITOF12 || d.op == Op::VITOF15;
            const unsigned sh = (d.op == Op::VITOF0 || d.op == Op::VFTOI0)   ? 0u
                                : (d.op == Op::VITOF4 || d.op == Op::VFTOI4) ? 4u
                                : (d.op == Op::VITOF12 || d.op == Op::VFTOI12) ? 12u
                                                                               : 15u;
            set_vf(d.ft, std::string(itof ? "ops::vitof(" : "ops::vftoi(") + vf(d.ft) + ", " + vf(d.fs) + ", " + dest +
                             fmt(", %uu)", sh));
            return true;
        }
        case Op::VABS:
            set_vf(d.ft, "ops::vabs(" + vf(d.ft) + ", " + vf(d.fs) + ", " + dest + ")");
            return true;
        case Op::VMOVE:
            set_vf(d.ft, "ops::vmerge(" + vf(d.ft) + ", " + vf(d.fs) + ", " + dest + ")");
            return true;
        case Op::VMR32:
            set_vf(d.ft, "ops::vmr32(" + vf(d.ft) + ", " + vf(d.fs) + ", " + dest + ")");
            return true;
        case Op::VCLIP:
            line("ctx->vi[18] = ops::vclip(ctx->vi[18], " + vf(d.fs) + ", " + vf(d.ft) + ".w[3]);");
            return true;
        case Op::VNOP:
        case Op::VWAITQ:  // Q completes at once in macro mode
            return true;
        case Op::VLQI:
            set_vf(d.ft, "ops::vmerge(" + vf(d.ft) + ", ops::vu0_load(ctx->vu0_mem, " + vi(d.fs) + "), " + dest + ")");
            set_vi(d.fs, "ops::vi_inc(" + vi(d.fs) + ")");
            return true;
        case Op::VLQD:
            set_vi(d.fs, "ops::vi_dec(" + vi(d.fs) + ")");
            set_vf(d.ft, "ops::vmerge(" + vf(d.ft) + ", ops::vu0_load(ctx->vu0_mem, " + vi(d.fs) + "), " + dest + ")");
            return true;
        case Op::VSQI:
            line("ops::vu0_store(ctx->vu0_mem, " + vi(d.ft) + ", " + vf(d.fs) + ", " + dest + ");");
            set_vi(d.ft, "ops::vi_inc(" + vi(d.ft) + ")");
            return true;
        case Op::VSQD:
            set_vi(d.ft, "ops::vi_dec(" + vi(d.ft) + ")");
            line("ops::vu0_store(ctx->vu0_mem, " + vi(d.ft) + ", " + vf(d.fs) + ", " + dest + ");");
            return true;
        case Op::VILWR:
            set_vi(d.ft, "ops::vilwr(ctx->vu0_mem, " + vi(d.fs) + ", " + dest + ")");
            return true;
        case Op::VISWR:
            line("ops::viswr(ctx->vu0_mem, " + vi(d.fs) + ", " + vi(d.ft) + ", " + dest + ");");
            return true;
        case Op::VDIV:
            line("ctx->vi[22] = ops::vdiv(" + vf(d.fs) + fmt(".w[%u], ", unsigned(d.fsf)) + vf(d.ft) +
                 fmt(".w[%u], ctx->vi[16]);", unsigned(d.ftf)));
            return true;
        case Op::VSQRT:
            line("ctx->vi[22] = ops::vsqrt(" + vf(d.ft) + fmt(".w[%u], ctx->vi[16]);", unsigned(d.ftf)));
            return true;
        case Op::VRSQRT:
            line("ctx->vi[22] = ops::vrsqrt(" + vf(d.fs) + fmt(".w[%u], ", unsigned(d.fsf)) + vf(d.ft) +
                 fmt(".w[%u], ctx->vi[16]);", unsigned(d.ftf)));
            return true;
        case Op::VMTIR:
            set_vi(d.ft, "ops::vmtir(" + vf(d.fs) + fmt(".w[%u])", unsigned(d.fsf)));
            return true;
        case Op::VMFIR:
            set_vf(d.ft, "ops::vmfir(" + vf(d.ft) + ", " + vi(d.fs) + ", " + dest + ")");
            return true;
        case Op::VRNEXT:
            line("ctx->vi[20] = ops::vrnext(ctx->vi[20]);");
            set_vf(d.ft, "ops::vrget(" + vf(d.ft) + ", ctx->vi[20], " + dest + ")");
            return true;
        case Op::VRGET:
            set_vf(d.ft, "ops::vrget(" + vf(d.ft) + ", ctx->vi[20], " + dest + ")");
            return true;
        case Op::VRINIT:
            line("ctx->vi[20] = ops::vrinit(" + vf(d.fs) + fmt(".w[%u]);", unsigned(d.fsf)));
            return true;
        case Op::VRXOR:
            line("ctx->vi[20] = ops::vrxor(ctx->vi[20], " + vf(d.fs) + fmt(".w[%u]);", unsigned(d.fsf)));
            return true;
        case Op::VIADD:
            set_vi(d.fd, "ops::viadd(" + vi(d.fs) + ", " + vi(d.ft) + ")");
            return true;
        case Op::VISUB:
            set_vi(d.fd, "ops::visub(" + vi(d.fs) + ", " + vi(d.ft) + ")");
            return true;
        case Op::VIAND:
            set_vi(d.fd, "ops::viand(" + vi(d.fs) + ", " + vi(d.ft) + ")");
            return true;
        case Op::VIOR:
            set_vi(d.fd, "ops::vior(" + vi(d.fs) + ", " + vi(d.ft) + ")");
            return true;
        case Op::VIADDI:
            set_vi(d.ft, "ops::viaddi(" + vi(d.fs) + fmt(", %d)", int(d.imm)));
            return true;
        default:  // VCALLMS / VCALLMSR: VU0 micro mode is M5 (block terminators; kept for slots)
            handover(i.pc, cyc_before, "VU0 micro program start (M5)");
            return false;
        }
    }

    // ------------------------------------------------------------------ one instruction

    /// Emits a non-terminator instruction. `cyc_after` = cycles of this block executed once this
    /// instruction is done; `next_expr` = where the interpreter would continue after it (used by
    /// the post-store exit check). Returns false when the instruction handed control over (the
    /// rest of the block is unreachable from here).
    bool emit_plain(const IrInst& i, u32 cyc_after, const std::string& next_expr) {
        const Decoded& d = i.d;
        line("// " + disasm(i));
        if (r5900::is_nop(i.word)) return true;  // sll $zero, $zero, 0: nothing to do
        const u8 rs = d.rs, rt = d.rt, rd = d.rd, sa = d.sa;
        const s32 imm = d.imm;
        const u32 cyc_before = cyc_after - d.cycles;
        // Memory helpers get the block's cycles up to and including this instruction, so an
        // MMIO access sees the interpreter's cycle (rt::MmioClock, DECISIONS #61).
        const std::string at = mem_at(cyc_after);

        switch (d.group) {
        case Group::Cop2Macro:
            return emit_cop2(i, cyc_before, cyc_after, next_expr);
        case Group::Invalid:
            handover(i.pc, cyc_before, "invalid encoding");
            return false;
        case Group::Nop:    // SYNC, PREF
        case Group::Cache:  // no cache model
            return true;
        default:
            break;
        }

        // Effective address of loads and stores.
        auto ea = [&]() { return "const u32 ea = " + r32(rs) + " + " + imm_u32(imm) + ";"; };
        auto store_tail = [&]() { exit_check(cyc_after, next_expr); };

        switch (d.op) {
        // ------------------------------------------------------------------- 32-bit ALU
        case Op::ADD:
        case Op::ADDU:
            set_gpr(rd, "ops::add32(" + r32(rs) + ", " + r32(rt) + ")");
            return true;
        case Op::SUB:
        case Op::SUBU:
            set_gpr(rd, "ops::sub32(" + r32(rs) + ", " + r32(rt) + ")");
            return true;
        case Op::ADDI:
        case Op::ADDIU:
            set_gpr(rt, "ops::add32(" + r32(rs) + ", " + imm_u32(imm) + ")");
            return true;
        case Op::LUI:
            set_gpr(rt, fmt("ops::lui(0x%xu)", unsigned(imm) & 0xFFFFu));
            return true;
        case Op::SLT:
            set_gpr(rd, "ops::slt64(" + r64(rs) + ", " + r64(rt) + ")");
            return true;
        case Op::SLTU:
            set_gpr(rd, "ops::sltu64(" + r64(rs) + ", " + r64(rt) + ")");
            return true;
        case Op::SLTI:
            set_gpr(rt, "ops::slt64(" + r64(rs) + ", " + imm_u64(imm) + ")");
            return true;
        case Op::SLTIU:
            set_gpr(rt, "ops::sltu64(" + r64(rs) + ", " + imm_u64(imm) + ")");
            return true;
        case Op::AND:
            set_gpr(rd, r64(rs) + " & " + r64(rt));
            return true;
        case Op::OR:
            set_gpr(rd, r64(rs) + " | " + r64(rt));
            return true;
        case Op::XOR:
            set_gpr(rd, r64(rs) + " ^ " + r64(rt));
            return true;
        case Op::NOR:
            set_gpr(rd, "~(" + r64(rs) + " | " + r64(rt) + ")");
            return true;
        case Op::ANDI:
            set_gpr(rt, r64(rs) + " & " + uimm_u64(imm));
            return true;
        case Op::ORI:
            set_gpr(rt, r64(rs) + " | " + uimm_u64(imm));
            return true;
        case Op::XORI:
            set_gpr(rt, r64(rs) + " ^ " + uimm_u64(imm));
            return true;
        case Op::MOVZ:
            if (rd == 0) {
                line("// write to $zero dropped");
            } else if (rt == 0) {  // $zero is always zero: unconditional move
                set_gpr(rd, r64(rs));
            } else {
                line("if (" + r64(rt) + " == 0) " + fmt("ctx->gpr[%u].d[0] = ", unsigned(rd)) + r64(rs) + ";");
            }
            return true;
        case Op::MOVN:
            if (rd == 0 || rt == 0) {  // rt == $zero: never moves
                line("// no effect");
            } else {
                line("if (" + r64(rt) + " != 0) " + fmt("ctx->gpr[%u].d[0] = ", unsigned(rd)) + r64(rs) + ";");
            }
            return true;
        case Op::MFSA:
            set_gpr(rd, "ops::sext32(ctx->sa)");
            return true;
        case Op::MTSA:
            line("ctx->sa = ops::mtsa(" + r32(rs) + ");");
            return true;
        case Op::MTSAB:
            line("ctx->sa = ops::mtsab(" + r32(rs) + ", " + imm_u32(imm) + ");");
            return true;
        case Op::MTSAH:
            line("ctx->sa = ops::mtsah(" + r32(rs) + ", " + imm_u32(imm) + ");");
            return true;

        // ------------------------------------------------------------------- 64-bit ALU
        case Op::DADD:
        case Op::DADDU:
            set_gpr(rd, "ops::add64(" + r64(rs) + ", " + r64(rt) + ")");
            return true;
        case Op::DSUB:
        case Op::DSUBU:
            set_gpr(rd, "ops::sub64(" + r64(rs) + ", " + r64(rt) + ")");
            return true;
        case Op::DADDI:
        case Op::DADDIU:
            set_gpr(rt, "ops::add64(" + r64(rs) + ", " + imm_u64(imm) + ")");
            return true;

        // ----------------------------------------------------------------------- shifts
        case Op::SLL:
            set_gpr(rd, "ops::sll32(" + r32(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::SRL:
            set_gpr(rd, "ops::srl32(" + r32(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::SRA:
            set_gpr(rd, "ops::sra32(" + r32(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::SLLV:
            set_gpr(rd, "ops::sll32(" + r32(rt) + ", " + r32(rs) + ")");
            return true;
        case Op::SRLV:
            set_gpr(rd, "ops::srl32(" + r32(rt) + ", " + r32(rs) + ")");
            return true;
        case Op::SRAV:
            set_gpr(rd, "ops::sra32(" + r32(rt) + ", " + r32(rs) + ")");
            return true;
        case Op::DSLL:
            set_gpr(rd, "ops::dsll(" + r64(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::DSRL:
            set_gpr(rd, "ops::dsrl(" + r64(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::DSRA:
            set_gpr(rd, "ops::dsra(" + r64(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::DSLL32:
            set_gpr(rd, "ops::dsll32(" + r64(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::DSRL32:
            set_gpr(rd, "ops::dsrl32(" + r64(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::DSRA32:
            set_gpr(rd, "ops::dsra32(" + r64(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        case Op::DSLLV:
            set_gpr(rd, "ops::dsll(" + r64(rt) + ", " + r32(rs) + ")");
            return true;
        case Op::DSRLV:
            set_gpr(rd, "ops::dsrl(" + r64(rt) + ", " + r32(rs) + ")");
            return true;
        case Op::DSRAV:
            set_gpr(rd, "ops::dsra(" + r64(rt) + ", " + r32(rs) + ")");
            return true;

        // --------------------------------------------------------------- HI/LO, mult/div
        case Op::MFHI:
            set_gpr(rd, "ctx->hi.d[0]");
            return true;
        case Op::MFLO:
            set_gpr(rd, "ctx->lo.d[0]");
            return true;
        case Op::MTHI:
            line("ctx->hi.d[0] = " + r64(rs) + ";");
            return true;
        case Op::MTLO:
            line("ctx->lo.d[0] = " + r64(rs) + ";");
            return true;
        case Op::MFHI1:
            set_gpr(rd, "ctx->hi.d[1]");
            return true;
        case Op::MFLO1:
            set_gpr(rd, "ctx->lo.d[1]");
            return true;
        case Op::MTHI1:
            line("ctx->hi.d[1] = " + r64(rs) + ";");
            return true;
        case Op::MTLO1:
            line("ctx->lo.d[1] = " + r64(rs) + ";");
            return true;
        case Op::MULT:
        case Op::MULTU:
        case Op::MULT1:
        case Op::MULTU1:
        case Op::MADD:
        case Op::MADDU:
        case Op::MADD1:
        case Op::MADDU1: {
            const int lane = (d.op == Op::MULT1 || d.op == Op::MULTU1 || d.op == Op::MADD1 || d.op == Op::MADDU1) ? 1 : 0;
            const bool is_madd = d.op == Op::MADD || d.op == Op::MADDU || d.op == Op::MADD1 || d.op == Op::MADDU1;
            const bool is_signed = d.op == Op::MULT || d.op == Op::MULT1 || d.op == Op::MADD || d.op == Op::MADD1;
            std::string call;
            if (is_madd) {
                call = std::string(is_signed ? "ops::madd32(" : "ops::maddu32(") +
                       fmt("ops::madd_acc_word(ctx->hi, %d), ops::madd_acc_word(ctx->lo, %d), ", lane, lane) + r32(rs) +
                       ", " + r32(rt) + ")";
            } else {
                call = std::string(is_signed ? "ops::mult32(" : "ops::multu32(") + r32(rs) + ", " + r32(rt) + ")";
            }
            open();
            line("const ops::MulDiv m = " + call + ";");
            line(fmt("ctx->lo.d[%d] = m.lo;", lane));
            line(fmt("ctx->hi.d[%d] = m.hi;", lane));
            set_gpr(rd, "m.lo");
            close();
            return true;
        }
        case Op::DIV:
        case Op::DIVU:
        case Op::DIV1:
        case Op::DIVU1: {
            const int lane = (d.op == Op::DIV1 || d.op == Op::DIVU1) ? 1 : 0;
            const bool is_signed = d.op == Op::DIV || d.op == Op::DIV1;
            open();
            line(std::string("const ops::MulDiv m = ") + (is_signed ? "ops::div32(" : "ops::divu32(") + r32(rs) + ", " +
                 r32(rt) + ");");
            line(fmt("ctx->lo.d[%d] = m.lo;", lane));
            line(fmt("ctx->hi.d[%d] = m.hi;", lane));
            close();
            return true;
        }

        // -------------------------------------------------------------------------- MMI
        // Whole-register operands (r128) and whole-register results (set_gpr128), the lane
        // rules being the same ps2::ops helpers the interpreter calls, in the same operand
        // order. HI/LO-producing forms assign ctx->lo / ctx->hi whole from the helper's struct.
        case Op::PLZCW:  // 64-bit result into d[0]; the upper half of rd is kept
            set_gpr(rd, "ops::plzcw(" + r64(rs) + ")");
            return true;
        case Op::PMFHL_LW:
            set_gpr128(rd, "ops::pmfhl_lw(ctx->hi, ctx->lo)");
            return true;
        case Op::PMFHL_UW:
            set_gpr128(rd, "ops::pmfhl_uw(ctx->hi, ctx->lo)");
            return true;
        case Op::PMFHL_SLW:
            set_gpr128(rd, "ops::pmfhl_slw(ctx->hi, ctx->lo)");
            return true;
        case Op::PMFHL_LH:
            set_gpr128(rd, "ops::pmfhl_lh(ctx->hi, ctx->lo)");
            return true;
        case Op::PMFHL_SH:
            set_gpr128(rd, "ops::pmfhl_sh(ctx->hi, ctx->lo)");
            return true;
        case Op::PMTHL_LW:
            set_hilo128("ops::pmthl_lw(ctx->hi, ctx->lo, " + r128(rs) + ")");
            return true;
        case Op::PSLLH:
        case Op::PSRLH:
        case Op::PSRAH:
        case Op::PSLLW:
        case Op::PSRLW:
        case Op::PSRAW: {
            const char* h = d.op == Op::PSLLH ? "psllh" : d.op == Op::PSRLH ? "psrlh" : d.op == Op::PSRAH ? "psrah"
                          : d.op == Op::PSLLW ? "psllw" : d.op == Op::PSRLW ? "psrlw" : "psraw";
            set_gpr128(rd, std::string("ops::") + h + "(" + r128(rt) + fmt(", %uu)", unsigned(sa)));
            return true;
        }
        case Op::PSLLVW:
        case Op::PSRLVW:
        case Op::PSRAVW: {
            const char* h = d.op == Op::PSLLVW ? "psllvw" : d.op == Op::PSRLVW ? "psrlvw" : "psravw";
            set_gpr128(rd, std::string("ops::") + h + "(" + r128(rt) + ", " + r128(rs) + ")");
            return true;
        }
        case Op::QFSRV:
            set_gpr128(rd, "ops::qfsrv(" + r128(rs) + ", " + r128(rt) + ", ctx->sa)");
            return true;
        case Op::PMFHI:
            set_gpr128(rd, "ctx->hi");
            return true;
        case Op::PMFLO:
            set_gpr128(rd, "ctx->lo");
            return true;
        case Op::PMTHI:
            line("ctx->hi = " + r128(rs) + ";");
            return true;
        case Op::PMTLO:
            line("ctx->lo = " + r128(rs) + ";");
            return true;
        // rd <- f(rs, rt)
        case Op::PADDW: case Op::PSUBW: case Op::PCGTW: case Op::PMAXW:
        case Op::PADDH: case Op::PSUBH: case Op::PCGTH: case Op::PMAXH:
        case Op::PADDB: case Op::PSUBB: case Op::PCGTB:
        case Op::PADDSW: case Op::PSUBSW: case Op::PEXTLW: case Op::PPACW:
        case Op::PADDSH: case Op::PSUBSH: case Op::PEXTLH: case Op::PPACH:
        case Op::PADDSB: case Op::PSUBSB: case Op::PEXTLB: case Op::PPACB:
        case Op::PCEQW: case Op::PMINW: case Op::PADSBH: case Op::PCEQH: case Op::PMINH: case Op::PCEQB:
        case Op::PADDUW: case Op::PSUBUW: case Op::PEXTUW:
        case Op::PADDUH: case Op::PSUBUH: case Op::PEXTUH:
        case Op::PADDUB: case Op::PSUBUB: case Op::PEXTUB:
        case Op::PINTH: case Op::PCPYLD: case Op::PAND: case Op::PXOR:
        case Op::PINTEH: case Op::PCPYUD: case Op::POR: case Op::PNOR:
            set_gpr128(rd, std::string("ops::") + r5900::mnemonic(d.op) + "(" + r128(rs) + ", " + r128(rt) + ")");
            return true;
        // rd <- f(rt)
        case Op::PEXT5: case Op::PPAC5: case Op::PABSW: case Op::PABSH:
        case Op::PEXEH: case Op::PREVH: case Op::PEXEW: case Op::PROT3W:
        case Op::PEXCH: case Op::PCPYH: case Op::PEXCW:
            set_gpr128(rd, std::string("ops::") + r5900::mnemonic(d.op) + "(" + r128(rt) + ")");
            return true;
        // HI/LO (+ rd) <- f(rs, rt)
        case Op::PMULTW: case Op::PMULTUW: case Op::PMULTH: case Op::PHMADH: case Op::PHMSBH:
            set_mulhilo128(rd, std::string("ops::") + r5900::mnemonic(d.op) + "(" + r128(rs) + ", " + r128(rt) + ")");
            return true;
        // HI/LO (+ rd) <- f(HI, LO, rs, rt)
        case Op::PMADDW: case Op::PMSUBW: case Op::PMADDUW:
        case Op::PMADDH: case Op::PMSUBH:
            set_mulhilo128(rd, std::string("ops::") + r5900::mnemonic(d.op) + "(ctx->hi, ctx->lo, " + r128(rs) + ", " +
                                   r128(rt) + ")");
            return true;
        // HI/LO <- f(rs, rt)
        case Op::PDIVW: case Op::PDIVUW: case Op::PDIVBW:
            set_hilo128(std::string("ops::") + r5900::mnemonic(d.op) + "(" + r128(rs) + ", " + r128(rt) + ")");
            return true;

        // ------------------------------------------------------------------------ loads
        case Op::LB:
        case Op::LBU:
        case Op::LH:
        case Op::LHU:
        case Op::LW:
        case Op::LWU:
        case Op::LD: {
            const char* reader = "";
            const char* wrap = "";
            switch (d.op) {
            case Op::LB: reader = "rt::mem_read8"; wrap = "ops::sext8"; break;
            case Op::LBU: reader = "rt::mem_read8"; wrap = "u64"; break;
            case Op::LH: reader = "rt::mem_read16"; wrap = "ops::sext16"; break;
            case Op::LHU: reader = "rt::mem_read16"; wrap = "u64"; break;
            case Op::LW: reader = "rt::mem_read32"; wrap = "ops::sext32"; break;
            case Op::LWU: reader = "rt::mem_read32"; wrap = "u64"; break;
            default: reader = "rt::mem_read64"; wrap = ""; break;
            }
            open();
            line(ea());
            if (rt == 0) {
                line(std::string("(void)") + reader + "(ctx, ea" + at + ");  // load into $zero: the read still happens");
            } else if (*wrap) {
                set_gpr(rt, std::string(wrap) + "(" + reader + "(ctx, ea" + at + "))");
            } else {
                set_gpr(rt, std::string(reader) + "(ctx, ea" + at + ")");
            }
            close();
            return true;
        }
        case Op::LQ:
            open();
            line(ea());
            if (rt == 0) {
                line("(void)rt::mem_read128(ctx, ea" + at + ");  // load into $zero: the read still happens");
            } else {
                line(fmt("ctx->gpr[%u] = rt::mem_read128(ctx, ea", unsigned(rt)) + at + ");");
            }
            close();
            return true;
        case Op::LWL:
        case Op::LWR: {
            open();
            line(ea());
            line("const u32 word = rt::mem_read32(ctx, ea & ~3u" + at + ");");
            if (rt == 0) {
                line("(void)word;  // load into $zero: the read still happens");
            } else if (d.op == Op::LWL) {
                set_gpr(rt, "ops::sext32(ops::lwl_merge(word, ea & 3u, " + r32(rt) + "))");
            } else {
                // LWR keeps rt's bits 63..32 unless it loaded the whole word (ops::lwr_load).
                set_gpr(rt, "ops::lwr_load(word, ea & 3u, " + r64(rt) + ")");
            }
            close();
            return true;
        }
        case Op::LDL:
        case Op::LDR: {
            const char* merge = d.op == Op::LDL ? "ops::ldl_merge" : "ops::ldr_merge";
            open();
            line(ea());
            line("const u64 dw = rt::mem_read64(ctx, ea & ~7u" + at + ");");
            if (rt == 0) {
                line("(void)dw;  // load into $zero: the read still happens");
            } else {
                set_gpr(rt, std::string(merge) + "(dw, ea & 7u, " + r64(rt) + ")");
            }
            close();
            return true;
        }

        // ----------------------------------------------------------------------- stores
        case Op::SB:
            open();
            line(ea());
            line("rt::mem_write8(ctx, ea, u8(" + r32(rt) + ")" + at + ");");
            store_tail();
            close();
            return true;
        case Op::SH:
            open();
            line(ea());
            line("rt::mem_write16(ctx, ea, u16(" + r32(rt) + ")" + at + ");");
            store_tail();
            close();
            return true;
        case Op::SW:
            open();
            line(ea());
            line("rt::mem_write32(ctx, ea, " + r32(rt) + at + ");");
            store_tail();
            close();
            return true;
        case Op::SD:
            open();
            line(ea());
            line("rt::mem_write64(ctx, ea, " + r64(rt) + at + ");");
            store_tail();
            close();
            return true;
        case Op::SQ:
            open();
            line(ea());
            line(fmt("rt::mem_write128(ctx, ea, ctx->gpr[%u]", unsigned(rt)) + at + ");");
            store_tail();
            close();
            return true;
        case Op::SWL:
        case Op::SWR: {
            const char* merge = d.op == Op::SWL ? "ops::swl_merge" : "ops::swr_merge";
            open();
            line(ea());
            line("const u32 a = ea & ~3u;");
            line("const u32 mem = rt::mem_read32(ctx, a" + at + ");");
            line(std::string("rt::mem_write32(ctx, a, ") + merge + "(" + r32(rt) + ", ea & 3u, mem)" + at + ");");
            store_tail();
            close();
            return true;
        }
        case Op::SDL:
        case Op::SDR: {
            const char* merge = d.op == Op::SDL ? "ops::sdl_merge" : "ops::sdr_merge";
            open();
            line(ea());
            line("const u32 a = ea & ~7u;");
            line("const u64 mem = rt::mem_read64(ctx, a" + at + ");");
            line(std::string("rt::mem_write64(ctx, a, ") + merge + "(" + r64(rt) + ", ea & 7u, mem)" + at + ");");
            store_tail();
            close();
            return true;
        }

        // ------------------------------------------------------------------------- COP1
        // The same ps2::ops COP1 helpers the interpreter calls, same operands, same order;
        // FCR31 is passed by reference (ctx->fcr31) exactly as interp.cpp does.
        case Op::LWC1:
            open();
            line(ea());
            line(fpr(d.ft) + " = rt::mem_read32(ctx, ea" + at + ");");
            close();
            return true;
        case Op::SWC1:
            open();
            line(ea());
            line("rt::mem_write32(ctx, ea, " + fpr(d.ft) + at + ");");
            store_tail();
            close();
            return true;
        case Op::MFC1:
            set_gpr(rt, "ops::sext32(" + fpr(d.fs) + ")");
            return true;
        case Op::MTC1:
            line(fpr(d.fs) + " = " + r32(rt) + ";");
            return true;
        case Op::CFC1:
            set_gpr(rt, fmt("ops::sext32(ops::cfc1(ctx->fcr31, %uu))", unsigned(d.fs)));
            return true;
        case Op::CTC1:
            line(fmt("ctx->fcr31 = ops::ctc1(ctx->fcr31, %uu, ", unsigned(d.fs)) + r32(rt) + ");");
            return true;
        case Op::ADD_S:
        case Op::SUB_S:
        case Op::MUL_S:
        case Op::DIV_S:
        case Op::RSQRT_S: {
            const char* h = d.op == Op::ADD_S ? "add_s" : d.op == Op::SUB_S ? "sub_s" : d.op == Op::MUL_S ? "mul_s"
                          : d.op == Op::DIV_S ? "div_s" : "rsqrt_s";
            line(fpr(d.fd) + " = ops::" + h + "(" + fpr(d.fs) + ", " + fpr(d.ft) + ", ctx->fcr31);");
            return true;
        }
        case Op::SQRT_S:  // the R5900 reads ft
            line(fpr(d.fd) + " = ops::sqrt_s(" + fpr(d.ft) + ", ctx->fcr31);");
            return true;
        case Op::ABS_S:
            line(fpr(d.fd) + " = ops::abs_s(" + fpr(d.fs) + ");");
            return true;
        case Op::MOV_S:
            line(fpr(d.fd) + " = " + fpr(d.fs) + ";");
            return true;
        case Op::NEG_S:
            line(fpr(d.fd) + " = ops::neg_s(" + fpr(d.fs) + ");");
            return true;
        case Op::ADDA_S:
        case Op::SUBA_S:
        case Op::MULA_S: {
            const char* h = d.op == Op::ADDA_S ? "add_s" : d.op == Op::SUBA_S ? "sub_s" : "mul_s";
            line("ctx->acc = ops::" + std::string(h) + "(" + fpr(d.fs) + ", " + fpr(d.ft) + ", ctx->fcr31);");
            return true;
        }
        case Op::MADD_S:
        case Op::MSUB_S:
            line(fpr(d.fd) + " = ops::" + (d.op == Op::MADD_S ? "madd_s" : "msub_s") + "(ctx->acc, " + fpr(d.fs) + ", " +
                 fpr(d.ft) + ", ctx->fcr31);");
            return true;
        case Op::MADDA_S:
        case Op::MSUBA_S:
            line(std::string("ctx->acc = ops::") + (d.op == Op::MADDA_S ? "madd_s" : "msub_s") + "(ctx->acc, " + fpr(d.fs) +
                 ", " + fpr(d.ft) + ", ctx->fcr31);");
            return true;
        case Op::CVT_W_S:
            line(fpr(d.fd) + " = ops::cvt_w_s(" + fpr(d.fs) + ");");
            return true;
        case Op::CVT_S_W:
            line(fpr(d.fd) + " = ops::cvt_s_w(" + fpr(d.fs) + ");");
            return true;
        case Op::MAX_S:
            line(fpr(d.fd) + " = ops::max_s(" + fpr(d.fs) + ", " + fpr(d.ft) + ");");
            return true;
        case Op::MIN_S:
            line(fpr(d.fd) + " = ops::min_s(" + fpr(d.fs) + ", " + fpr(d.ft) + ");");
            return true;
        case Op::C_F_S:
            line("ctx->fcr31 = ops::c_f_s(ctx->fcr31);");
            return true;
        case Op::C_EQ_S:
        case Op::C_LT_S:
        case Op::C_LE_S: {
            const char* h = d.op == Op::C_EQ_S ? "c_eq_s" : d.op == Op::C_LT_S ? "c_lt_s" : "c_le_s";
            line("ctx->fcr31 = ops::" + std::string(h) + "(ctx->fcr31, " + fpr(d.fs) + ", " + fpr(d.ft) + ");");
            return true;
        }

        // ------------------------------------------------------------------------- COP0
        case Op::MFC0: {
            if (!ps2::ops::cop0_modelled(rd)) {
                handover(i.pc, cyc_before, "COP0 register not modelled");
                return false;
            }
            // Same helper as the interpreter; `cyc_after` = this block's cycles so far, which
            // ctx->cycles does not hold yet (ops::cop0_now). Reads have side effects only on the
            // lazily synced performance counters, so a read into $zero still happens.
            const std::string call = fmt("ops::cop0_mfc0(ctx, 0x%08xu, %uu)", i.word, cyc_after);
            if (rt == 0) {
                line("(void)" + call + ";");
            } else {
                set_gpr(rt, "ops::sext32(" + call + ")");
            }
            return true;
        }
        case Op::MTC0: {
            if (!ps2::ops::cop0_modelled(rd)) {
                handover(i.pc, cyc_before, "COP0 register not modelled");
                return false;
            }
            line(fmt("ops::cop0_mtc0(ctx, 0x%08xu, ", i.word) + r32(rt) + fmt(", %uu);", cyc_after));
            exit_check(cyc_after, next_expr);
            return true;
        }
        case Op::EI:
            line("ops::cop0_ei(ctx);");
            exit_check(cyc_after, next_expr);
            return true;
        case Op::DI:
            line("ctx->cop0_status &= ~ops::kCop0StatusEie;");
            return true;
        case Op::TLBR:
        case Op::TLBWI:
        case Op::TLBWR:
        case Op::TLBP:
            handover(i.pc, cyc_before, "TLB op (no TLB model)");
            return false;

        default:
            // Control flow, SYSCALL/BREAK, traps and ERET are block terminators and never reach
            // here; anything else is a table row this emitter does not know.
            handover(i.pc, cyc_before, "not translated by this emitter");
            return false;
        }
    }

    // ------------------------------------------------------------------ one block

    u32 cur_block_ = 0;  // start of the block being emitted (back-edge test in transfer())
    u32 span_ = 0;       // its cycles on its longest path (RECOMP_BLOCK_GUARD, exit_check)

    void emit_block(const IrBlock& b) {
        cur_block_ = b.start;
        out_ += fmt("B_%08x:", b.start);
        out_ += "\n";
        indent_ = 1;
        open();
        u32 span = 0;  // the block's cycles on its longest path (every instruction executed)
        for (const IrInst& i : b.insts) span += i.d.cycles;
        span_ = span;
        line(fmt("RECOMP_BLOCK_GUARD(ctx, %uu, 0x%08xu);", span, b.start));

        const std::size_t n = b.insts.size();
        u32 cyc = 0;  // cycles of this block executed natively so far

        // How many leading instructions are plain (before the terminator, if any).
        std::size_t plain_count = n;
        switch (b.term) {
        case Term::Fallthrough:
            plain_count = n;
            break;
        case Term::Unimplemented:
        case Term::Invalid:
            plain_count = 0;
            while (plain_count < n && b.insts[plain_count].pc < b.target) ++plain_count;
            break;
        case Term::Syscall:
        case Term::Trap:
            plain_count = n > 0 ? n - 1 : 0;
            break;
        default:  // control flow with an optional delay slot
            plain_count = n > (b.has_delay_slot ? 2u : 1u) ? n - (b.has_delay_slot ? 2u : 1u) : 0;
            break;
        }

        for (std::size_t k = 0; k < plain_count; ++k) {
            const IrInst& i = b.insts[k];
            cyc += i.d.cycles;
            if (!emit_plain(i, cyc, fmt("0x%08xu", i.pc + 4u))) {
                close();
                return;
            }
        }

        switch (b.term) {
        case Term::Fallthrough:
            cycles(cyc);
            transfer(b.fallthrough);
            break;
        case Term::Unimplemented:
            if (likely_slot_guard(b, b.target, cyc, "taken branch-likely, its delay slot is not translated", true)) break;
            handover(b.target, cyc, "untranslated instruction (COP2 / ERET / BCz slot pair)");
            break;
        case Term::Invalid:
            if (likely_slot_guard(b, b.target, cyc, "taken branch-likely, its delay slot is an invalid encoding", true)) break;
            handover(b.target, cyc, "invalid encoding");
            break;
        case Term::Syscall: {
            const IrInst& t = b.insts[n - 1];
            line("// " + disasm(t));
            handover(t.pc, cyc, "SYSCALL / BREAK (kernel HLE runs in the interpreter)");
            break;
        }
        case Term::Trap: {
            const IrInst& t = b.insts[n - 1];
            line("// " + disasm(t));
            open();
            line("const bool cond = " + trap_cond(t.d) + ";");
            line("if (cond) {");
            ++indent_;
            handover(t.pc, cyc, "trap taken: the interpreter raises it");
            --indent_;
            line("}");
            close();
            cyc += t.d.cycles;
            cycles(cyc);
            transfer(b.fallthrough);
            break;
        }
        default:
            emit_control_flow(b, plain_count, cyc);
            break;
        }
        close();
    }

    /// Branch / jump terminator (index `ti`) with its delay slot. `emit_plain` is the single
    /// authority on what can be translated: if it hands over while emitting the slot, everything
    /// emitted for this terminator is unwound and the interpreter takes the pair from the branch
    /// pc (never from the slot pc, which would drop the branch).
    void emit_control_flow(const IrBlock& b, std::size_t ti, u32 cyc) {
        const std::size_t mark = out_.size();
        const int indent_mark = indent_;
        slot_failed_ = false;
        emit_control_flow_impl(b, ti, cyc);
        if (!slot_failed_) return;
        out_.resize(mark);
        indent_ = indent_mark;
        const IrInst& t = b.insts[ti];
        line("// " + disasm(t));
        if (ti + 1 < b.insts.size()) line("// " + disasm(b.insts[ti + 1]));
        handover(t.pc, cyc, "delay slot holds an instruction this emitter does not translate");
    }
    bool slot_failed_ = false;

    void emit_control_flow_impl(const IrBlock& b, std::size_t ti, u32 cyc) {
        const IrInst& t = b.insts[ti];
        const IrInst* slot = (b.has_delay_slot && ti + 1 < b.insts.size()) ? &b.insts[ti + 1] : nullptr;
        const Decoded& d = t.d;
        const u32 cyc_t = cyc + d.cycles;
        const u32 cyc_all = cyc_t + (slot ? slot->d.cycles : 0);
        const std::string link = link_literal(t.pc);

        line("// " + disasm(t));

        // A slot the emitter would not translate: the interpreter runs the pair from the
        // branch, before any link write or target read happens here.
        if (slot && hands_over(slot->d)) {
            if (likely_slot_guard(b, t.pc, cyc, "taken branch-likely, its delay slot is not translated", false)) return;
            line("// " + disasm(*slot));
            handover(t.pc, cyc, "delay slot holds an untranslated instruction");
            return;
        }

        auto emit_slot = [&](const std::string& next_expr) {
            if (!slot) return true;
            const bool ok = emit_plain(*slot, cyc_all, next_expr);
            if (!ok) slot_failed_ = true;
            return ok;
        };
        auto next_static = [&](u32 addr) { return fmt("0x%08xu", addr); };

        switch (b.term) {
        case Term::Branch: {
            open();
            const std::string cond = branch_cond(d, cyc_t);
            line("const bool cond = " + cond + ";");
            if (d.op == Op::BLTZAL || d.op == Op::BGEZAL) set_gpr(31, link);
            std::string next_expr;
            if (cond == "true") next_expr = next_static(b.target);
            else if (cond == "false") next_expr = next_static(b.fallthrough);
            else next_expr = "cond ? " + next_static(b.target) + " : " + next_static(b.fallthrough);
            if (!emit_slot(next_expr)) {
                close();
                return;
            }
            cycles(cyc_all);
            line("if (cond) {");
            ++indent_;
            transfer(b.target);
            --indent_;
            line("}");
            transfer(b.fallthrough);
            close();
            break;
        }
        case Term::BranchLikely: {
            open();
            line("const bool cond = " + branch_cond(d, cyc_t) + ";");
            if (d.op == Op::BLTZALL || d.op == Op::BGEZALL) set_gpr(31, link);
            line("if (cond) {");
            ++indent_;
            if (emit_slot(next_static(b.target))) {
                cycles(cyc_all);
                transfer(b.target);
            }
            --indent_;
            line("}");
            line("// not taken: the delay slot is annulled");
            cycles(cyc_t);
            transfer(b.fallthrough);
            close();
            break;
        }
        case Term::Jump:
            if (!emit_slot(next_static(b.target))) return;
            cycles(cyc_all);
            transfer(b.target);
            break;
        case Term::Call:
            set_gpr(31, link);
            if (!emit_slot(next_static(b.target))) return;
            cycles(cyc_all);
            line("// call: the dispatcher looks the callee up (no direct C-to-C calls at M0)");
            line(fmt("RECOMP_RETURN_TO(ctx, 0x%08xu);", b.target));
            break;
        case Term::JumpIndirect:
        case Term::Return:
            open();
            line("const u32 target = " + r32(d.rs) + ";");
            if (!emit_slot("target")) {
                close();
                return;
            }
            cycles(cyc_all);
            line("RECOMP_RETURN_TO(ctx, target);");
            close();
            break;
        case Term::CallIndirect:
            open();
            line("const u32 target = " + r32(d.rs) + ";  // read before the link write: rd may equal rs");
            set_gpr(d.rd, link);
            if (!emit_slot("target")) {
                close();
                return;
            }
            cycles(cyc_all);
            line("RECOMP_RETURN_TO(ctx, target);");
            close();
            break;
        default:
            handover(t.pc, cyc, "unexpected terminator");
            break;
        }
    }

    static u64 ops_link(u32 pc) { return ps2::ops::link_address(pc); }
    /// The link value as a C++ literal: 32-bit form when it fits (every user-space pc), else the
    /// full sign-extended 64-bit value.
    static std::string link_literal(u32 pc) {
        const u64 v = ops_link(pc);
        if (v <= 0xFFFFFFFFull) return fmt("0x%08xull", unsigned(v));
        return fmt("0x%016llxull", static_cast<unsigned long long>(v));
    }
};

// ------------------------------------------------------------------------------ file helpers

/// True when `path` exists and holds exactly `text`.
bool same_content(const std::filesystem::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return false;
    std::string have;
    char buf[65536];
    std::size_t n;
    while (have.size() <= text.size() && (n = std::fread(buf, 1, sizeof buf, f)) > 0) have.append(buf, n);
    const bool ok = std::ferror(f) == 0;
    std::fclose(f);
    return ok && have == text;
}

/// Writes `text` to `path` unless the file already holds exactly that text. Leaving an unchanged
/// file untouched keeps its mtime, so a profile round rebuilds only the TUs whose text changed
/// (M1.9: rounds 2+ of the fixed-point loop recompiled every TU before).
bool write_file(const std::filesystem::path& path, const std::string& text, std::string& error) {
    if (same_content(path, text)) return true;
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) {
        error = "cannot open " + path.string() + " for writing";
        return false;
    }
    const bool ok = text.empty() || std::fwrite(text.data(), 1, text.size(), f) == text.size();
    const bool closed = std::fclose(f) == 0;
    if (!ok || !closed) {
        error = "cannot write " + path.string();
        return false;
    }
    return true;
}

std::string json_str(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                out += fmt("\\u%04x", unsigned(static_cast<unsigned char>(c)));
            } else {
                out += c;
            }
        }
    }
    out += '"';
    return out;
}

std::string dispatch_table_text(const std::vector<std::pair<u32, std::string>>& entries,
                                const std::vector<std::string>& symbols) {
    std::string out;
    out += "// Generated by recomp (stage 4 emit): dispatch table, one entry per translated basic block.\n";
    out += "// Do not edit: regenerate with `recomp emit`.\n";
    out += "#include \"recomp/dispatch.h\"\n\n";
    for (const std::string& s : symbols) out += "extern \"C\" void " + s + "(recomp::rt::Ctx*);\n";
    if (entries.empty()) {
        out += "\nextern \"C\" const recomp::rt::EntryTable g_recomp_entries = {nullptr, 0u};\n";
        return out;
    }
    out += "\nextern \"C\" const recomp::rt::Entry g_recomp_entry_array[] = {\n";
    for (const auto& e : entries) out += fmt("    {0x%08xu, &", e.first) + e.second + "},\n";
    out += "};\n\n";
    out += fmt("extern \"C\" const recomp::rt::EntryTable g_recomp_entries = {g_recomp_entry_array, %uu};\n",
               unsigned(entries.size()));
    return out;
}

std::string image_text(const Image& image, const std::string& title) {
    std::string out;
    out += "// Generated by recomp (stage 4 emit): the embedded guest image.\n";
    out += "// Do not edit: regenerate with `recomp emit`.\n";
    out += "#include \"recomp/abi.h\"\n#include \"recomp/image.h\"\n\nnamespace {\n\n";
    for (std::size_t s = 0; s < image.segments.size(); ++s) {
        const Segment& seg = image.segments[s];
        if (seg.bytes.empty()) continue;
        out += fmt("const unsigned char seg%u[%u] = {", unsigned(s), unsigned(seg.bytes.size()));
        for (std::size_t i = 0; i < seg.bytes.size(); ++i) {
            if (i % 16 == 0) out += "\n   ";
            out += fmt(" 0x%02x,", unsigned(seg.bytes[i]));
        }
        out += "\n};\n\n";
    }
    if (!image.segments.empty()) {
        out += fmt("const recomp::rt::EmbeddedSegment segments[%u] = {\n", unsigned(image.segments.size()));
        for (std::size_t s = 0; s < image.segments.size(); ++s) {
            const Segment& seg = image.segments[s];
            const std::string bytes = seg.bytes.empty() ? std::string("nullptr") : fmt("seg%u", unsigned(s));
            out += fmt("    {0x%08xu, 0x%08xu, 0x%08xu, ", seg.vaddr, seg.memsz, u32(seg.bytes.size())) + bytes + "},\n";
        }
        out += "};\n\n";
    }
    out += "}  // namespace\n\n";
    out += "extern \"C\" const recomp::rt::EmbeddedImage g_recomp_image = {\n";
    out += fmt("    0x%08xu,\n", image.entry);
    out += fmt("    %uu,\n", unsigned(image.segments.size()));
    out += image.segments.empty() ? "    nullptr,\n" : "    segments,\n";
    out += "    " + json_str(title) + ",\n";
    out += "    recomp::rt::kAbiVersion,\n";
    out += "};\n";
    return out;
}

}  // namespace

std::string function_symbol(u32 entry) { return fmt("fn_%08x", entry); }

std::string emit_function_text(const IrFunction& fn) {
    if (!fn.liftable) return {};
    FunctionEmitter e(fn);
    return e.run();
}

EmitResult emit(const Image& image, const std::vector<IrFunction>& functions, const EmitOptions& opts) {
    EmitResult res;

    // Entry order, whatever the caller's order; duplicates are a caller bug.
    std::vector<const IrFunction*> order;
    for (const IrFunction& f : functions) order.push_back(&f);
    std::stable_sort(order.begin(), order.end(),
                     [](const IrFunction* a, const IrFunction* b) { return a->entry < b->entry; });
    for (std::size_t i = 1; i < order.size(); ++i) {
        if (order[i]->entry == order[i - 1]->entry) {
            res.error = fmt("duplicate function entry 0x%08x (%s, %s)", order[i]->entry, order[i - 1]->name.c_str(),
                            order[i]->name.c_str());
            return res;
        }
    }

    const std::filesystem::path gen = opts.out_dir / "gen";
    std::error_code ec;
    std::filesystem::create_directories(gen, ec);
    if (ec) {
        res.error = "cannot create " + gen.string() + ": " + ec.message();
        return res;
    }

    const std::string title = opts.title.empty() ? image.title : opts.title;
    std::vector<std::string> symbols;
    std::string manifest_functions;
    std::string manifest_skipped;
    std::string manifest_tus;

    for (const IrFunction* f : order) {
        if (!f->liftable) {
            res.skipped.emplace_back(f->entry, f->reason);
            if (!manifest_skipped.empty()) manifest_skipped += ",\n";
            manifest_skipped += "    {\"name\": " + json_str(f->name) + fmt(", \"entry\": \"0x%08x\", \"end\": \"0x%08x\", ", f->entry, f->end) +
                                "\"reason\": " + json_str(f->reason) + "}";
            continue;
        }
        const std::string sym = function_symbol(f->entry);
        const std::string file = sym + ".cpp";
        const std::filesystem::path path = gen / file;
        if (!write_file(path, emit_function_text(*f), res.error)) return res;
        res.tus.push_back(path);
        symbols.push_back(sym);
        for (const IrBlock& b : f->blocks) res.entries.emplace_back(b.start, sym);
        if (!manifest_functions.empty()) manifest_functions += ",\n";
        manifest_functions += "    {\"name\": " + json_str(f->name) +
                              fmt(", \"entry\": \"0x%08x\", \"end\": \"0x%08x\", \"blocks\": %u, \"cycles\": %u, \"tu\": \"gen/",
                                  f->entry, f->end, unsigned(f->blocks.size()), f->cycle_estimate) +
                              file + "\"}";
        if (!manifest_tus.empty()) manifest_tus += ", ";
        manifest_tus += "\"gen/" + file + "\"";
    }

    // Block-level entries, sorted by address; an address claimed by two functions keeps the
    // lower-entry function (its switch has a case for it either way).
    std::stable_sort(res.entries.begin(), res.entries.end(),
                     [](const std::pair<u32, std::string>& a, const std::pair<u32, std::string>& b) { return a.first < b.first; });
    res.entries.erase(std::unique(res.entries.begin(), res.entries.end(),
                                  [](const std::pair<u32, std::string>& a, const std::pair<u32, std::string>& b) {
                                      return a.first == b.first;
                                  }),
                      res.entries.end());

    const std::filesystem::path table_path = gen / "dispatch_table.cpp";
    if (!write_file(table_path, dispatch_table_text(res.entries, symbols), res.error)) return res;
    res.tus.push_back(table_path);
    const std::filesystem::path image_path = gen / "image.cpp";
    if (!write_file(image_path, image_text(image, title), res.error)) return res;
    res.tus.push_back(image_path);
    if (!manifest_tus.empty()) manifest_tus += ", ";
    manifest_tus += "\"gen/dispatch_table.cpp\", \"gen/image.cpp\"";

    std::string manifest_entries;
    for (const auto& e : res.entries) {
        if (!manifest_entries.empty()) manifest_entries += ",\n";
        manifest_entries += fmt("    {\"addr\": \"0x%08x\", \"fn\": \"", e.first) + e.second + "\"}";
    }

    std::string manifest = "{\n";
    manifest += "  \"title\": " + json_str(title) + ",\n";
    manifest += fmt("  \"entry\": \"0x%08x\",\n", image.entry);
    manifest += fmt("  \"abi_version\": %u,\n", rt::kAbiVersion);
    manifest += "  \"tus\": [" + manifest_tus + "],\n";
    manifest += "  \"functions\": [\n" + manifest_functions + (manifest_functions.empty() ? "" : "\n") + "  ],\n";
    manifest += "  \"skipped\": [\n" + manifest_skipped + (manifest_skipped.empty() ? "" : "\n") + "  ],\n";
    manifest += "  \"entries\": [\n" + manifest_entries + (manifest_entries.empty() ? "" : "\n") + "  ]\n";
    manifest += "}\n";
    if (!write_file(gen / "manifest.json", manifest, res.error)) return res;

    res.ok = true;
    return res;
}

}  // namespace recomp::emit
