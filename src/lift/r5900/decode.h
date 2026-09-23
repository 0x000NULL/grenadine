// R5900 instruction decoder: one 32-bit word -> Op + operand fields + static attributes.
//
// The instruction inventory is the X-macro table r5900_table.inc (shared with the interpreter and
// the emitter). This header owns the enums the table's `form` and `group` columns name, and the
// Decoded record every consumer reads. decode() never fails: unknown encodings yield Op::Invalid
// with the raw fields still extracted.
//
// NOP policy: `sll $0,$0,0` (word 0) decodes as Op::SLL; is_nop(word) identifies it. There is no
// synthetic NOP row (see the table header).
#pragma once
#include "common/types.h"

namespace recomp::r5900 {

/// Every R5900 instruction, in table order. Count and Invalid follow the last row.
enum class Op : u16 {
#define R5900_OP(n, m, f, g, c) n,
#include "lift/r5900/r5900_table.inc"
#undef R5900_OP
    Count,
    Invalid,
};

/// Operand format: which raw fields carry meaning for this Op and how the immediate is formed.
/// Field positions (standard MIPS word): rs 25..21, rt 20..16, rd 15..11, sa 10..6, funct 5..0,
/// imm16 15..0, target26 25..0. COP1 aliases: ft = rt, fs = rd, fd = sa. COP2 macro words also
/// carry dest 24..21 (xyzw mask, bit 3 = x), bc 1..0, fsf 22..21, ftf 24..23.
enum class Form : u8 {
    None,        // no operand fields (SYNC, TLBR, ERET, EI, DI, VNOP, VWAITQ, VCALLMSR)
    RdRsRt,      // rd <- rs op rt (also MULT-family: rd optional LO copy)
    RdRtRs,      // rd <- rt shifted by rs (SLLV, DSRAV, PSLLVW ...)
    RdRtSa,      // rd <- rt shifted by sa (SLL, DSLL32, PSLLH ...)
    RdRs,        // rd <- f(rs) (JALR, PLZCW)
    RdRt,        // rd <- f(rt) (PABSW, PEXEH, PEXT5 ...)
    Rd,          // rd <- HI/LO/SA (MFHI, MFLO, MFSA, MFHI1, PMFHI, PMFHL.*)
    Rs,          // HI/LO/SA <- rs (JR, MTHI, MTLO, MTSA, MTHI1, PMTHI, PMTHL.LW)
    RsRt,        // rs, rt only, result to HI/LO (DIV, DIVU, DIV1, PDIVW ...)
    RtRsImm,     // rt <- rs op sext(imm16)
    RtRsUImm,    // rt <- rs op zext(imm16) (ANDI, ORI, XORI)
    RtImm,       // rt <- sext(imm16) << 16 (LUI); imm holds sext(imm16)
    RsRtOff,     // branch on (rs, rt), imm = sext(offset16) in words
    RsOff,       // branch on rs, imm = sext(offset16) in words
    Off,         // BCzF/T/FL/TL, imm = sext(offset16) in words
    Target26,    // J/JAL, target = raw 26-bit field
    RtBaseOff,   // GPR load/store: rt, base = rs, imm = sext(offset16)
    FtBaseOff,   // COP load/store: ft (= rt), base = rs, imm = sext(offset16)
    HintBaseOff, // CACHE/PREF: op/hint = rt, base = rs, imm = sext(offset16)
    RsRtCode,    // conditional trap: rs, rt, code = bits 15..6
    RsImm,       // rs with sext(imm16) (TGEI.., MTSAB, MTSAH)
    Code20,      // SYSCALL/BREAK: code = bits 25..6
    RtCop,       // MFC0/MTC0: rt, cop0 register = rd
    RtFs,        // MFC1/MTC1/CFC1/CTC1: rt, fs (= rd)
    FdFsFt,      // fd <- fs op ft
    FdFs,        // fd <- f(fs)
    FdFt,        // fd <- f(ft) (SQRT.S: the R5900 reads ft)
    FsFt,        // fs, ft only (ADDA.S family, C.cond.S)
    RtVf,        // QMFC2/QMTC2/CFC2/CTC2: rt, vf/vi register = rd, interlock = bit 0
    VFdFsFt,     // fd.dest <- fs op ft
    VFdFsFtBc,   // fd.dest <- fs op ft.bc
    VFdFs,       // fd.dest <- fs op Q/I
    VFsFt,       // ACC <- fs op ft (VADDA family, VOPMULA, VCLIP)
    VFsFtBc,     // ACC <- fs op ft.bc
    VFs,         // ACC <- fs op Q/I; VRINIT/VRXOR use fs.fsf
    VFtFs,       // ft.dest <- f(fs) (VABS, VFTOIn, VITOFn, VMOVE, VMR32)
    VFt,         // ft.dest <- R (VRNEXT, VRGET)
    VDivQ,       // Q <- fs.fsf / ft.ftf (VDIV, VRSQRT); VSQRT uses ft.ftf only
    VIdIsIt,     // id <- is op it, integer fields id = sa, is = rd, it = rt
    VItIsImm5,   // it <- is + sext(imm5), imm5 = bits 10..6 (VIADDI)
    VFtIs,       // ft.dest <- (is) (VLQI, VLQD, VMFIR)
    VFsIt,       // (it) <- fs.dest (VSQI, VSQD)
    VItIs,       // it <-> (is).dest (VILWR, VISWR)
    VItFs,       // it <- fs.fsf (VMTIR)
    VImm15,      // VCALLMS, imm = bits 20..6 (VU0 micro address / 8)
    Count,
};

/// Dispatch class. Invalid is only ever paired with Op::Invalid.
enum class Group : u8 {
    Alu,
    Alu64,
    Shift,
    MulDiv,
    MulDiv1,
    Load,
    Store,
    Branch,
    BranchLikely,
    Jump,
    JumpIndirect,
    Trap,
    Syscall,
    Cop0,
    Cop1,
    Cop2Macro,
    Mmi,
    Cache,
    Nop,
    Invalid,
    Count,
};

struct Decoded {
    Op op = Op::Invalid;
    u32 word = 0;
    // Raw fields, always extracted regardless of form.
    u8 rs = 0, rt = 0, rd = 0, sa = 0;
    u8 fs = 0, ft = 0, fd = 0;  // COP1/COP2 aliases of rd/rt/sa
    s32 imm = 0;                // per form: sext16, zext16, sext5, zext15; 0 if the form has none
    u32 target = 0;             // raw 26-bit field for Target26, else 0
    u32 code = 0;               // trap code (10-bit) / syscall-break code (20-bit), else 0
    u8 dest = 0;                // COP2 macro dest mask, bit 3 = x .. bit 0 = w
    u8 bc = 0;                  // COP2 broadcast component (0 x, 1 y, 2 z, 3 w)
    u8 fsf = 0, ftf = 0;        // COP2 VDIV-family component selectors
    bool interlock = false;     // COP2 transfer ".I" bit
    // Static attributes copied from the table row.
    Form form = Form::None;
    Group group = Group::Invalid;
    u8 cycles = 0;
    // Derived.
    bool is_branch = false;      // group Branch or BranchLikely
    bool is_likely = false;      // group BranchLikely (delay slot annulled when not taken)
    bool has_delay_slot = false; // branches and jumps (not ERET, not SYSCALL)
    bool writes_gpr = false;     // true iff gpr_written != 0 may be written
    u8 gpr_written = 0;          // destination GPR number, 0 when none / $zero
};

/// Decode one instruction word. Never aborts; unknown encodings give Op::Invalid.
Decoded decode(u32 word);

/// Assembler mnemonic, "<invalid>" for Op::Invalid, "" for anything out of range.
const char* mnemonic(Op op);
/// Table columns for an Op (Invalid / out of range: Form::None, Group::Invalid, 0 cycles).
Form form(Op op);
Group group(Op op);
u8 cycles(Op op);

/// True for branches (incl. likely and BCz), jumps, indirect jumps and ERET.
bool is_control_flow(Op op);

/// The architectural NOP encoding.
constexpr bool is_nop(u32 word) {
    return word == 0u;
}

/// Static successor for Branch/BranchLikely (pc + 4 + imm * 4) and Jump ((pc + 4) & 0xF0000000 |
/// target << 2). Returns 0 for anything whose target is not static (JR, JALR, ERET, non-control
/// flow).
u32 branch_target(u32 pc, const Decoded& d);

}  // namespace recomp::r5900
