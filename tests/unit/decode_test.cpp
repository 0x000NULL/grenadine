#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <cstring>

#include "lift/r5900/decode.h"

using namespace recomp;
using namespace recomp::r5900;

namespace {

struct Vector {
    u32 word;
    Op op;
    u8 rs, rt, rd, sa;
    s32 imm;
    u32 target;
};

constexpr Vector kVectors[] = {
#define V(word, op, rs, rt, rd, sa, imm, target) {word, op, rs, rt, rd, sa, imm, target},
#include "support/r5900_vectors.inc"
#undef V
};
constexpr std::size_t kVectorCount = sizeof(kVectors) / sizeof(kVectors[0]);
constexpr std::size_t kOpCount = static_cast<std::size_t>(Op::Count);

static_assert(kVectorCount >= 150, "STATUS.md item 7 acceptance: at least 150 vectors");

}  // namespace

TEST_CASE("decode: every vector decodes to its Op with its raw fields") {
    for (const Vector& v : kVectors) {
        CAPTURE(v.word);
        CAPTURE(mnemonic(v.op));
        const Decoded d = decode(v.word);
        CHECK(d.op == v.op);
        CHECK(d.word == v.word);
        CHECK(d.rs == v.rs);
        CHECK(d.rt == v.rt);
        CHECK(d.rd == v.rd);
        CHECK(d.sa == v.sa);
        CHECK(d.imm == v.imm);
        CHECK(d.target == v.target);
        // Round trip: the raw fields must reassemble the word's register bits.
        const u32 regs = (u32(d.rs) << 21) | (u32(d.rt) << 16) | (u32(d.rd) << 11) | (u32(d.sa) << 6);
        CHECK(regs == (v.word & 0x03FFFFC0u));
        // COP aliases.
        CHECK(d.fs == d.rd);
        CHECK(d.ft == d.rt);
        CHECK(d.fd == d.sa);
        // Attributes come from the table and agree with the accessors.
        CHECK(static_cast<std::size_t>(d.op) < kOpCount);
        CHECK(d.form == form(d.op));
        CHECK(d.group == group(d.op));
        CHECK(d.cycles == cycles(d.op));
        CHECK(d.cycles >= 1);
        CHECK(d.group != Group::Invalid);
        // Derived flags are a pure function of the group.
        CHECK(d.is_branch == (d.group == Group::Branch || d.group == Group::BranchLikely));
        CHECK(d.is_likely == (d.group == Group::BranchLikely));
        CHECK(d.has_delay_slot ==
              (d.is_branch || d.group == Group::Jump || d.group == Group::JumpIndirect));
        CHECK(d.writes_gpr == (d.gpr_written != 0));
        CHECK(is_control_flow(d.op) == (d.has_delay_slot || d.op == Op::ERET));
    }
}

TEST_CASE("decode: vectors cover every table row and every group") {
    bool seen_op[kOpCount] = {};
    bool seen_group[static_cast<std::size_t>(Group::Count)] = {};
    for (const Vector& v : kVectors) {
        seen_op[static_cast<std::size_t>(v.op)] = true;
        seen_group[static_cast<std::size_t>(group(v.op))] = true;
    }
    for (std::size_t i = 0; i < kOpCount; ++i) {
        CAPTURE(mnemonic(static_cast<Op>(i)));
        CHECK(seen_op[i]);
    }
    for (std::size_t g = 0; g < static_cast<std::size_t>(Group::Invalid); ++g) {
        CAPTURE(g);
        CHECK(seen_group[g]);
    }
}

TEST_CASE("decode: table columns are populated for every Op below Count") {
    for (std::size_t i = 0; i < kOpCount; ++i) {
        const Op op = static_cast<Op>(i);
        CAPTURE(i);
        const char* m = mnemonic(op);
        REQUIRE(m != nullptr);
        CHECK(std::strlen(m) > 0);
        CHECK(cycles(op) >= 1);
        CHECK(group(op) != Group::Invalid);
        CHECK(group(op) != Group::Count);
        CHECK(form(op) != Form::Count);
    }
    CHECK(std::strcmp(mnemonic(Op::Invalid), "<invalid>") == 0);
    CHECK(std::strcmp(mnemonic(Op::Count), "") == 0);
    CHECK(cycles(Op::Invalid) == 0);
    CHECK(group(Op::Invalid) == Group::Invalid);
    CHECK(form(Op::Invalid) == Form::None);
    // Non-1 cycle costs are the documented ones only.
    CHECK(cycles(Op::MULT) == 4);
    CHECK(cycles(Op::DIV) == 37);
    CHECK(cycles(Op::DIVU1) == 37);
    CHECK(cycles(Op::PDIVW) == 37);
    CHECK(cycles(Op::DIV_S) == 8);
    CHECK(cycles(Op::RSQRT_S) == 14);
    CHECK(cycles(Op::VDIV) == 7);
    CHECK(cycles(Op::VRSQRT) == 13);
    CHECK(cycles(Op::ADD) == 1);
    CHECK(cycles(Op::LW) == 1);
}

TEST_CASE("decode: reserved and undefined encodings are Op::Invalid, never an abort") {
    const u32 bad[] = {
        0x4C000000u,               // op 0x13 (COP3, absent on the EE)
        0x74000000u,               // op 0x1D (reserved)
        0xC0000000u,               // op 0x30 LL: not on the R5900 (ps2tek "----")
        0xD4000000u,               // op 0x35 LDC1: absent
        0xF4000000u,               // op 0x3D SDC1: absent
        0xC8000000u,               // op 0x32 LWC2: absent
        0xE8000000u,               // op 0x3A SWC2: absent
        0x00000001u,               // SPECIAL funct 0x01 (hole)
        0x00000005u,               // SPECIAL funct 0x05 (hole)
        0x0000001Cu,               // SPECIAL funct 0x1C DMULT: absent
        0x0000001Eu,               // SPECIAL funct 0x1E DDIV: absent
        0x00000035u,               // SPECIAL funct 0x35 (hole between TEQ and TNE)
        0x04040000u,               // REGIMM rt 0x04 (hole)
        0x041F0000u,               // REGIMM rt 0x1F (hole)
        0x40200000u,               // COP0 rs 0x01 (DMFC0 does not exist on the EE)
        0x41100000u,               // COP0 rs 0x08 BC0 with rt 0x10
        0x42000000u,               // COP0 CO funct 0x00 (hole)
        0x42000003u,               // COP0 CO funct 0x03 (hole)
        0x44200000u,               // COP1 rs 0x01 (DMFC1: absent)
        0x45040000u,               // COP1 BC1 with rt 4 (the EE has one condition bit)
        0x46200000u,               // COP1 fmt D: absent
        0x46000008u,               // COP1.S funct 0x08 (hole)
        0x46000021u,               // COP1.S funct 0x21 (CVT.D: absent)
        0x46800024u,               // COP1.W funct 0x24 (only CVT.S.W is valid under W)
        0x48000000u,               // COP2 rs 0 (MFC2 is not an EE encoding; QMFC2 is rs 1)
        0x48800000u,               // COP2 rs 4 (MTC2: absent)
        0x49040000u,               // COP2 BC2 with rt 4
        0x4A000033u,               // COP2 special1 funct 0x33 (hole)
        0x4A000036u,               // COP2 special1 funct 0x36 (hole)
        0x4A00003Au,               // COP2 special1 funct 0x3A (hole)
        0x4A0007FCu,               // COP2 special2 index 0x7C (beyond VRXOR)
        0x4A0004BEu,               // COP2 special2 index 0x4A (hole)
        0x4A0002BFu,               // COP2 special2 index 0x2B (hole between VMULA and VSUBA)
        0x70000002u,               // MMI funct 0x02 (hole)
        0x70000005u,               // MMI funct 0x05 (hole)
        0x70000035u,               // MMI funct 0x35 (hole between PSLLH and PSRLH)
        0x700002C8u,               // MMI0 sa 0x0B (hole)
        0x70000028u,               // MMI1 sa 0x00 (hole)
        0x70000049u,               // MMI2 sa 0x01 (hole)
        0x70000069u,               // MMI3 sa 0x01 (hole)
        0x70000170u,               // PMFHL sa 5 (variants stop at .SH = 4)
        0x70000071u,               // PMTHL sa 1 (only .LW = 0 exists)
        0xFFFFFFFFu,               // all ones: op 0x3F SD with junk fields is valid, so use...
    };
    for (u32 w : bad) {
        CAPTURE(w);
        const Decoded d = decode(w);
        if (w == 0xFFFFFFFFu) {
            // ...an explicit check that a fully-set word is still decoded (SD $ra,-1($ra)) and
            // does not trip anything.
            CHECK(d.op == Op::SD);
            continue;
        }
        CHECK(d.op == Op::Invalid);
        CHECK(d.group == Group::Invalid);
        CHECK(d.form == Form::None);
        CHECK(d.cycles == 0);
        CHECK(!d.writes_gpr);
        CHECK(!d.has_delay_slot);
        CHECK(!is_control_flow(d.op));
        CHECK(branch_target(0x00100000u, d) == 0);
    }
}

TEST_CASE("decode: NOP policy") {
    CHECK(is_nop(0u));
    CHECK(!is_nop(0x00000040u));  // sll $0,$0,1 is not the canonical nop
    const Decoded d = decode(0u);
    CHECK(d.op == Op::SLL);
    CHECK(d.rd == 0);
    CHECK(!d.writes_gpr);  // $zero is never a destination
    CHECK(d.group == Group::Shift);
}

TEST_CASE("decode: GPR write derivation") {
    CHECK(decode(0x0C040000u).gpr_written == 31);   // jal
    CHECK(decode(0x08040000u).writes_gpr == false); // j
    CHECK(decode(0x0320F809u).gpr_written == 31);   // jalr $t9 (rd = $ra)
    CHECK(decode(0x0320F809u).has_delay_slot);
    CHECK(decode(0x03E00008u).writes_gpr == false); // jr $ra
    CHECK(decode(0x04110002u).gpr_written == 31);   // bgezal $zero,+2
    CHECK(decode(0x04120002u).gpr_written == 31);   // bltzall
    CHECK(decode(0x04010002u).writes_gpr == false); // bgez
    CHECK(decode(0x8FBF001Cu).gpr_written == 31);   // lw $ra
    CHECK(decode(0xAFBF0000u).writes_gpr == false); // sw $ra
    CHECK(decode(0x7BA80000u).gpr_written == 8);    // lq $t0
    CHECK(decode(0x7FA80000u).writes_gpr == false); // sq $t0
    CHECK(decode(0x00851020u).gpr_written == 2);    // add $v0,$a0,$a1
    CHECK(decode(0x00850020u).writes_gpr == false); // add $zero,$a0,$a1
    CHECK(decode(0x3C021234u).gpr_written == 2);    // lui $v0
    CHECK(decode(0x00001012u).gpr_written == 2);    // mflo $v0
    CHECK(decode(0x00800011u).writes_gpr == false); // mthi $a0
    CHECK(decode(0x00431018u).gpr_written == 2);    // mult $v0,$v0,$v1 (rd form)
    CHECK(decode(0x00430018u).writes_gpr == false); // mult $v0,$v1 (rd = 0)
    CHECK(decode(0x0043001Au).writes_gpr == false); // div
    CHECK(decode(0x40086000u).gpr_written == 8);    // mfc0 $t0
    CHECK(decode(0x40886000u).writes_gpr == false); // mtc0 $t0
    CHECK(decode(0x44020000u).gpr_written == 2);    // mfc1 $v0
    CHECK(decode(0x4442F800u).gpr_written == 2);    // cfc1 $v0,$31
    CHECK(decode(0x44846000u).writes_gpr == false); // mtc1 $a0
    CHECK(decode(0xC48C0020u).writes_gpr == false); // lwc1 $f12 targets the FPR file
    CHECK(decode(0xD8810010u).writes_gpr == false); // lqc2 vf1
    CHECK(decode(0x48220800u).gpr_written == 2);    // qmfc2 $v0
    CHECK(decode(0x48A20800u).writes_gpr == false); // qmtc2 $v0
    CHECK(decode(0x48C20800u).writes_gpr == false); // ctc2 $v0
    CHECK(decode(0x70851000u).gpr_written == 2);    // madd $v0,$a0,$a1
    CHECK(decode(0x708510A8u).gpr_written == 2);    // pceqw $v0,$a0,$a1 (MMI1 sa 2)
    CHECK(decode(0x70001209u).gpr_written == 2);    // pmfhi $v0 (MMI2 sa 8)
    CHECK(decode(0x70800229u).writes_gpr == false); // pmthi $a0
}

TEST_CASE("decode: branch flags") {
    Decoded d = decode(0x1000FFFFu);  // beq $0,$0,-1
    CHECK(d.is_branch);
    CHECK(!d.is_likely);
    CHECK(d.has_delay_slot);
    CHECK(is_control_flow(d.op));

    d = decode(0x50430004u);  // beql $v0,$v1,+4
    CHECK(d.is_branch);
    CHECK(d.is_likely);
    CHECK(d.has_delay_slot);

    d = decode(0x04430004u);  // bgezl $v0,+4
    CHECK(d.is_likely);
    d = decode(0x04530004u);  // bgezall $v0,+4
    CHECK(d.is_likely);
    CHECK(d.gpr_written == 31);

    d = decode(0x45030004u);  // bc1tl +4
    CHECK(d.is_branch);
    CHECK(d.is_likely);
    d = decode(0x45010004u);  // bc1t +4
    CHECK(d.is_branch);
    CHECK(!d.is_likely);
    d = decode(0x41020004u);  // bc0fl
    CHECK(d.is_likely);
    d = decode(0x49020004u);  // bc2fl
    CHECK(d.is_likely);

    d = decode(0x08040000u);  // j
    CHECK(!d.is_branch);
    CHECK(d.has_delay_slot);
    CHECK(is_control_flow(d.op));
    d = decode(0x03E00008u);  // jr $ra
    CHECK(!d.is_branch);
    CHECK(d.has_delay_slot);
    CHECK(is_control_flow(d.op));

    d = decode(0x42000018u);  // eret
    CHECK(!d.is_branch);
    CHECK(!d.has_delay_slot);
    CHECK(is_control_flow(d.op));

    CHECK(!is_control_flow(Op::ADD));
    CHECK(!is_control_flow(Op::SYSCALL));
    CHECK(!is_control_flow(Op::TEQ));
    CHECK(!is_control_flow(Op::VCALLMS));
}

TEST_CASE("decode: branch_target") {
    // pc-relative: pc + 4 + imm * 4
    CHECK(branch_target(0x00100000u, decode(0x1000FFFFu)) == 0x00100000u);  // beq -1: self
    CHECK(branch_target(0x00100000u, decode(0x10430010u)) == 0x00100044u);  // beq +16
    CHECK(branch_target(0x00100000u, decode(0x1485FFFDu)) == 0x000FFFF8u);  // bne -3
    CHECK(branch_target(0x00100000u, decode(0x1CE08000u)) == 0x000E0004u);  // bgtz -0x8000
    CHECK(branch_target(0x00100000u, decode(0x18C07FFFu)) == 0x00120000u);  // blez +0x7fff
    CHECK(branch_target(0x00100000u, decode(0x50430004u)) == 0x00100014u);  // beql +4
    CHECK(branch_target(0x00100000u, decode(0x4501FFFEu)) == 0x000FFFFCu);  // bc1t -2
    CHECK(branch_target(0xFFFFFFF8u, decode(0x10000002u)) == 0x00000004u);  // wraps like the PC
    // J/JAL: (pc + 4) & 0xF0000000 | target << 2
    CHECK(branch_target(0x00100010u, decode(0x0C040000u)) == 0x00100000u);
    CHECK(branch_target(0x0FFFFFFCu, decode(0x08040000u)) == 0x10100000u);  // pc+4 crosses into 0x1...
    CHECK(branch_target(0x9FFFFFFCu, decode(0x08040000u)) == 0xA0100000u);  // high bits from pc+4
    CHECK(branch_target(0x80000000u, decode(0x0BFFFFFFu)) == 0x8FFFFFFCu);  // all target bits set
    // Register-relative jumps and non-control-flow have no static target.
    CHECK(branch_target(0x00100000u, decode(0x03E00008u)) == 0);  // jr
    CHECK(branch_target(0x00100000u, decode(0x0320F809u)) == 0);  // jalr
    CHECK(branch_target(0x00100000u, decode(0x42000018u)) == 0);  // eret
    CHECK(branch_target(0x00100000u, decode(0x00851020u)) == 0);  // add
}

TEST_CASE("decode: code fields") {
    CHECK(decode(0x0000000Cu).code == 0);            // syscall
    CHECK(decode(0x02AF3780u | 0x0Cu).code == 0xABCDE); // syscall 0xABCDE
    CHECK(decode(0x000001CDu).code == 7);            // break 7
    CHECK(decode(0x0085FFF4u).code == 0x3FF);        // teq $a0,$a1 code 0x3ff
    CHECK(decode(0x00850034u).code == 0);            // teq code 0
    CHECK(decode(0x00851020u).code == 0);            // add: no code
}

TEST_CASE("decode: immediates by form") {
    CHECK(decode(0x27BDFFF0u).imm == -16);          // addiu sign-extends
    CHECK(decode(0x2C438000u).imm == -0x8000);      // sltiu sign-extends too
    CHECK(decode(0x3084FFFFu).imm == 0xFFFF);       // andi zero-extends
    CHECK(decode(0x34848001u).imm == 0x8001);       // ori zero-extends
    CHECK(decode(0x3C028000u).imm == -0x8000);      // lui carries sext(imm16)
    CHECK(decode(0x8F99801Fu).imm == -0x7FE1);      // lw negative offset
    CHECK(decode(0x00851020u).imm == 0);            // R-type: no immediate
    CHECK(decode(0x03E00008u).imm == 0);
    CHECK(decode(0x08040000u).imm == 0);            // J-type: target, not imm
    CHECK(decode(0x08040000u).target == 0x40000);
    CHECK(decode(0x27BDFFF0u).target == 0);
}

TEST_CASE("decode: COP1 operand aliases") {
    Decoded d = decode(0x46041000u);  // add.s $f0,$f2,$f4
    CHECK(d.op == Op::ADD_S);
    CHECK(d.form == Form::FdFsFt);
    CHECK(d.fd == 0);
    CHECK(d.fs == 2);
    CHECK(d.ft == 4);
    d = decode(0x46800020u);  // cvt.s.w $f0,$f0 (fmt W)
    CHECK(d.op == Op::CVT_S_W);
    CHECK(d.rs == 0x14);
    d = decode(0x46001024u);  // cvt.w.s $f0,$f2 (fmt S)
    CHECK(d.op == Op::CVT_W_S);
    CHECK(d.rs == 0x10);
    CHECK(d.fs == 2);
    d = decode(0x46040184u);  // sqrt.s $f6,$f4: source is ft
    CHECK(d.op == Op::SQRT_S);
    CHECK(d.form == Form::FdFt);
    CHECK(d.ft == 4);
    CHECK(d.fd == 6);
}

TEST_CASE("decode: COP2 macro fields") {
    Decoded d = decode(0x4BE31068u);  // vadd.xyzw vf1,vf2,vf3
    CHECK(d.op == Op::VADD);
    CHECK(d.form == Form::VFdFsFt);
    CHECK(d.dest == 0xF);
    CHECK(d.fd == 1);
    CHECK(d.fs == 2);
    CHECK(d.ft == 3);
    CHECK(d.group == Group::Cop2Macro);

    d = decode(0x4A231068u);  // vadd.w vf1,vf2,vf3 (dest = w only)
    CHECK(d.op == Op::VADD);
    CHECK(d.dest == 0x1);

    d = decode(0x4BE31040u);  // vaddx.xyzw vf1,vf2,vf3x
    CHECK(d.op == Op::VADDbc);
    CHECK(d.bc == 0);
    d = decode(0x4BE31043u);  // vaddw
    CHECK(d.op == Op::VADDbc);
    CHECK(d.bc == 3);
    d = decode(0x4BE3105Bu);  // vmulw
    CHECK(d.op == Op::VMULbc);
    CHECK(d.bc == 3);

    d = decode(0x4B2313BCu);  // vdiv Q,vf2y,vf3z
    CHECK(d.op == Op::VDIV);
    CHECK(d.form == Form::VDivQ);
    CHECK(d.fs == 2);
    CHECK(d.ft == 3);
    CHECK(d.fsf == 1);
    CHECK(d.ftf == 2);
    CHECK(d.cycles == 7);

    d = decode(0x4A0310F2u | (0x1Fu << 6));  // viaddi vi3,vi2,-1
    CHECK(d.op == Op::VIADDI);
    CHECK(d.imm == -1);
    d = decode(0x4A031172u);  // viaddi vi3,vi2,5
    CHECK(d.op == Op::VIADDI);
    CHECK(d.imm == 5);

    d = decode(0x4A004038u);  // vcallms 0x800
    CHECK(d.op == Op::VCALLMS);
    CHECK(d.imm == 0x100);

    d = decode(0x4A0002FFu);  // vnop
    CHECK(d.op == Op::VNOP);
    CHECK(d.form == Form::None);
    d = decode(0x4A0003BFu);  // vwaitq (index 0x3B: fd 0xE, funct 0x3F)
    CHECK(d.op == Op::VWAITQ);
    CHECK(decode(0x4A0003BCu).op == Op::VDIV);  // ...whereas funct 0x3C at fd 0xE is vdiv

    d = decode(0x48220800u);  // qmfc2 $v0,vf1
    CHECK(d.op == Op::QMFC2);
    CHECK(!d.interlock);
    d = decode(0x48220801u);  // qmfc2.i
    CHECK(d.op == Op::QMFC2);
    CHECK(d.interlock);
}

TEST_CASE("decode: MMI sub-opcode selection uses funct then sa") {
    // MMI0 (funct 0x08) vs MMI1 (funct 0x28) share sa numbering; both must be resolved on funct.
    CHECK(decode(0x70851008u).op == Op::PADDW);   // funct 0x08, sa 0
    CHECK(decode(0x70851028u).op == Op::Invalid); // funct 0x28, sa 0: hole in MMI1
    CHECK(decode(0x70851048u).op == Op::PSUBW);   // sa 1, MMI0
    CHECK(decode(0x70851068u).op == Op::PABSW);   // sa 1, MMI1
    CHECK(decode(0x70851088u).op == Op::PCGTW);   // sa 2, MMI0
    CHECK(decode(0x708510A8u).op == Op::PCEQW);   // sa 2, MMI1
    CHECK(decode(0x70851009u).op == Op::PMADDW);  // funct 0x09 = MMI2, sa 0
    CHECK(decode(0x70851029u).op == Op::PMADDUW); // funct 0x29 = MMI3, sa 0
    CHECK(decode(0x70851488u).op == Op::PEXTLW);  // MMI0 sa 0x12
    CHECK(decode(0x708514A8u).op == Op::PEXTUW);  // MMI1 sa 0x12
    CHECK(decode(0x70851489u).op == Op::PAND);    // MMI2 sa 0x12
    CHECK(decode(0x708514A9u).op == Op::POR);     // MMI3 sa 0x12
    CHECK(decode(0x70851488u).form == Form::RdRsRt);
    CHECK(decode(0x70851030u).op == Op::PMFHL_LW);
    CHECK(decode(0x70851130u).op == Op::PMFHL_SH);
    CHECK(decode(0x70851170u).op == Op::Invalid);
    CHECK(decode(0x7000001Au).op == Op::DIV1);
    CHECK(decode(0x7000001Au).group == Group::MulDiv1);
    CHECK(decode(0x70000000u).group == Group::MulDiv);  // madd is the main pipeline
}
