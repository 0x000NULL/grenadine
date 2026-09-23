// R5900 decoder. Encodings come from ee_decode.h (ps2tek "EE Instruction Decoding"); per-Op
// attributes come from the X-macro table. Sub-tables are built constexpr with Op::Invalid as the
// default so every hole in the encoding space decodes to Op::Invalid without a branch.
#include "lift/r5900/decode.h"

#include <cstddef>

#include "lift/r5900/ee_decode.h"

namespace recomp::r5900 {
namespace {

namespace opc = ps2::ee::opc;
namespace mips = ps2::mips;

constexpr std::size_t kCount = static_cast<std::size_t>(Op::Count);

// ---------------------------------------------------------------- per-Op columns (table order)
const char* const kMnemonic[] = {
#define R5900_OP(n, m, f, g, c) m,
#include "lift/r5900/r5900_table.inc"
#undef R5900_OP
};
constexpr Form kForm[] = {
#define R5900_OP(n, m, f, g, c) Form::f,
#include "lift/r5900/r5900_table.inc"
#undef R5900_OP
};
constexpr Group kGroup[] = {
#define R5900_OP(n, m, f, g, c) Group::g,
#include "lift/r5900/r5900_table.inc"
#undef R5900_OP
};
constexpr u8 kCycles[] = {
#define R5900_OP(n, m, f, g, c) static_cast<u8>(c),
#include "lift/r5900/r5900_table.inc"
#undef R5900_OP
};
static_assert(sizeof(kMnemonic) / sizeof(kMnemonic[0]) == kCount);
static_assert(sizeof(kForm) / sizeof(kForm[0]) == kCount);
static_assert(sizeof(kGroup) / sizeof(kGroup[0]) == kCount);
static_assert(sizeof(kCycles) / sizeof(kCycles[0]) == kCount);

// ---------------------------------------------------------------- encoding sub-tables
template <std::size_t N>
struct OpTable {
    Op e[N];
    constexpr OpTable() : e{} {
        for (auto& x : e) x = Op::Invalid;
    }
    constexpr void set(u32 i, Op o) { e[i] = o; }
    /// Broadcast family: four consecutive slots (bc = x y z w) map to one Op.
    constexpr void set_bc(u32 i, Op o) {
        for (u32 k = 0; k < 4; ++k) e[i + k] = o;
    }
};

constexpr OpTable<64> make_main() {
    OpTable<64> t;
    t.set(opc::J, Op::J);
    t.set(opc::JAL, Op::JAL);
    t.set(opc::BEQ, Op::BEQ);
    t.set(opc::BNE, Op::BNE);
    t.set(opc::BLEZ, Op::BLEZ);
    t.set(opc::BGTZ, Op::BGTZ);
    t.set(opc::ADDI, Op::ADDI);
    t.set(opc::ADDIU, Op::ADDIU);
    t.set(opc::SLTI, Op::SLTI);
    t.set(opc::SLTIU, Op::SLTIU);
    t.set(opc::ANDI, Op::ANDI);
    t.set(opc::ORI, Op::ORI);
    t.set(opc::XORI, Op::XORI);
    t.set(opc::LUI, Op::LUI);
    t.set(opc::BEQL, Op::BEQL);
    t.set(opc::BNEL, Op::BNEL);
    t.set(opc::BLEZL, Op::BLEZL);
    t.set(opc::BGTZL, Op::BGTZL);
    t.set(opc::DADDI, Op::DADDI);
    t.set(opc::DADDIU, Op::DADDIU);
    t.set(opc::LDL, Op::LDL);
    t.set(opc::LDR, Op::LDR);
    t.set(opc::LQ, Op::LQ);
    t.set(opc::SQ, Op::SQ);
    t.set(opc::LB, Op::LB);
    t.set(opc::LH, Op::LH);
    t.set(opc::LWL, Op::LWL);
    t.set(opc::LW, Op::LW);
    t.set(opc::LBU, Op::LBU);
    t.set(opc::LHU, Op::LHU);
    t.set(opc::LWR, Op::LWR);
    t.set(opc::LWU, Op::LWU);
    t.set(opc::SB, Op::SB);
    t.set(opc::SH, Op::SH);
    t.set(opc::SWL, Op::SWL);
    t.set(opc::SW, Op::SW);
    t.set(opc::SDL, Op::SDL);
    t.set(opc::SDR, Op::SDR);
    t.set(opc::SWR, Op::SWR);
    t.set(opc::CACHE, Op::CACHE);
    t.set(opc::LWC1, Op::LWC1);
    t.set(opc::PREF, Op::PREF);
    t.set(opc::LQC2, Op::LQC2);
    t.set(opc::LD, Op::LD);
    t.set(opc::SWC1, Op::SWC1);
    t.set(opc::SQC2, Op::SQC2);
    t.set(opc::SD, Op::SD);
    // SPECIAL, REGIMM, COP0-2 and MMI stay Invalid here: classify() sub-decodes them.
    return t;
}

constexpr OpTable<64> make_special() {
    namespace s = opc::special;
    OpTable<64> t;
    t.set(s::SLL, Op::SLL);
    t.set(s::SRL, Op::SRL);
    t.set(s::SRA, Op::SRA);
    t.set(s::SLLV, Op::SLLV);
    t.set(s::SRLV, Op::SRLV);
    t.set(s::SRAV, Op::SRAV);
    t.set(s::JR, Op::JR);
    t.set(s::JALR, Op::JALR);
    t.set(s::MOVZ, Op::MOVZ);
    t.set(s::MOVN, Op::MOVN);
    t.set(s::SYSCALL, Op::SYSCALL);
    t.set(s::BREAK, Op::BREAK);
    t.set(s::SYNC, Op::SYNC);
    t.set(s::MFHI, Op::MFHI);
    t.set(s::MTHI, Op::MTHI);
    t.set(s::MFLO, Op::MFLO);
    t.set(s::MTLO, Op::MTLO);
    t.set(s::DSLLV, Op::DSLLV);
    t.set(s::DSRLV, Op::DSRLV);
    t.set(s::DSRAV, Op::DSRAV);
    t.set(s::MULT, Op::MULT);
    t.set(s::MULTU, Op::MULTU);
    t.set(s::DIV, Op::DIV);
    t.set(s::DIVU, Op::DIVU);
    t.set(s::ADD, Op::ADD);
    t.set(s::ADDU, Op::ADDU);
    t.set(s::SUB, Op::SUB);
    t.set(s::SUBU, Op::SUBU);
    t.set(s::AND, Op::AND);
    t.set(s::OR, Op::OR);
    t.set(s::XOR, Op::XOR);
    t.set(s::NOR, Op::NOR);
    t.set(s::MFSA, Op::MFSA);
    t.set(s::MTSA, Op::MTSA);
    t.set(s::SLT, Op::SLT);
    t.set(s::SLTU, Op::SLTU);
    t.set(s::DADD, Op::DADD);
    t.set(s::DADDU, Op::DADDU);
    t.set(s::DSUB, Op::DSUB);
    t.set(s::DSUBU, Op::DSUBU);
    t.set(s::TGE, Op::TGE);
    t.set(s::TGEU, Op::TGEU);
    t.set(s::TLT, Op::TLT);
    t.set(s::TLTU, Op::TLTU);
    t.set(s::TEQ, Op::TEQ);
    t.set(s::TNE, Op::TNE);
    t.set(s::DSLL, Op::DSLL);
    t.set(s::DSRL, Op::DSRL);
    t.set(s::DSRA, Op::DSRA);
    t.set(s::DSLL32, Op::DSLL32);
    t.set(s::DSRL32, Op::DSRL32);
    t.set(s::DSRA32, Op::DSRA32);
    return t;
}

constexpr OpTable<32> make_regimm() {
    namespace r = opc::regimm;
    OpTable<32> t;
    t.set(r::BLTZ, Op::BLTZ);
    t.set(r::BGEZ, Op::BGEZ);
    t.set(r::BLTZL, Op::BLTZL);
    t.set(r::BGEZL, Op::BGEZL);
    t.set(r::TGEI, Op::TGEI);
    t.set(r::TGEIU, Op::TGEIU);
    t.set(r::TLTI, Op::TLTI);
    t.set(r::TLTIU, Op::TLTIU);
    t.set(r::TEQI, Op::TEQI);
    t.set(r::TNEI, Op::TNEI);
    t.set(r::BLTZAL, Op::BLTZAL);
    t.set(r::BGEZAL, Op::BGEZAL);
    t.set(r::BLTZALL, Op::BLTZALL);
    t.set(r::BGEZALL, Op::BGEZALL);
    t.set(r::MTSAB, Op::MTSAB);
    t.set(r::MTSAH, Op::MTSAH);
    return t;
}

constexpr OpTable<64> make_cop0_co() {
    namespace c = opc::cop0::co;
    OpTable<64> t;
    t.set(c::TLBR, Op::TLBR);
    t.set(c::TLBWI, Op::TLBWI);
    t.set(c::TLBWR, Op::TLBWR);
    t.set(c::TLBP, Op::TLBP);
    t.set(c::ERET, Op::ERET);
    t.set(c::EI, Op::EI);
    t.set(c::DI, Op::DI);
    return t;
}

constexpr OpTable<64> make_cop1_s() {
    namespace s = opc::cop1::s;
    OpTable<64> t;
    t.set(s::ADD, Op::ADD_S);
    t.set(s::SUB, Op::SUB_S);
    t.set(s::MUL, Op::MUL_S);
    t.set(s::DIV, Op::DIV_S);
    t.set(s::SQRT, Op::SQRT_S);
    t.set(s::ABS, Op::ABS_S);
    t.set(s::MOV, Op::MOV_S);
    t.set(s::NEG, Op::NEG_S);
    t.set(s::RSQRT, Op::RSQRT_S);
    t.set(s::ADDA, Op::ADDA_S);
    t.set(s::SUBA, Op::SUBA_S);
    t.set(s::MULA, Op::MULA_S);
    t.set(s::MADD, Op::MADD_S);
    t.set(s::MSUB, Op::MSUB_S);
    t.set(s::MADDA, Op::MADDA_S);
    t.set(s::MSUBA, Op::MSUBA_S);
    t.set(s::CVT_W, Op::CVT_W_S);
    t.set(s::MAX, Op::MAX_S);
    t.set(s::MIN, Op::MIN_S);
    t.set(s::C_F, Op::C_F_S);
    t.set(s::C_EQ, Op::C_EQ_S);
    t.set(s::C_LT, Op::C_LT_S);
    t.set(s::C_LE, Op::C_LE_S);
    return t;
}

constexpr OpTable<64> make_cop2_s1() {
    namespace s = opc::cop2::s1;
    OpTable<64> t;
    t.set_bc(s::VADDbc, Op::VADDbc);
    t.set_bc(s::VSUBbc, Op::VSUBbc);
    t.set_bc(s::VMADDbc, Op::VMADDbc);
    t.set_bc(s::VMSUBbc, Op::VMSUBbc);
    t.set_bc(s::VMAXbc, Op::VMAXbc);
    t.set_bc(s::VMINIbc, Op::VMINIbc);
    t.set_bc(s::VMULbc, Op::VMULbc);
    t.set(s::VMULq, Op::VMULq);
    t.set(s::VMAXi, Op::VMAXi);
    t.set(s::VMULi, Op::VMULi);
    t.set(s::VMINIi, Op::VMINIi);
    t.set(s::VADDq, Op::VADDq);
    t.set(s::VMADDq, Op::VMADDq);
    t.set(s::VADDi, Op::VADDi);
    t.set(s::VMADDi, Op::VMADDi);
    t.set(s::VSUBq, Op::VSUBq);
    t.set(s::VMSUBq, Op::VMSUBq);
    t.set(s::VSUBi, Op::VSUBi);
    t.set(s::VMSUBi, Op::VMSUBi);
    t.set(s::VADD, Op::VADD);
    t.set(s::VMADD, Op::VMADD);
    t.set(s::VMUL, Op::VMUL);
    t.set(s::VMAX, Op::VMAX);
    t.set(s::VSUB, Op::VSUB);
    t.set(s::VMSUB, Op::VMSUB);
    t.set(s::VOPMSUB, Op::VOPMSUB);
    t.set(s::VMINI, Op::VMINI);
    t.set(s::VIADD, Op::VIADD);
    t.set(s::VISUB, Op::VISUB);
    t.set(s::VIADDI, Op::VIADDI);
    t.set(s::VIAND, Op::VIAND);
    t.set(s::VIOR, Op::VIOR);
    t.set(s::VCALLMS, Op::VCALLMS);
    t.set(s::VCALLMSR, Op::VCALLMSR);
    // 0x3C..0x3F are the special2 escape, left Invalid here.
    return t;
}

/// special2 index = (bits 10..6 << 2) | (bits 1..0), so 0..127; valid entries stop at 0x43.
constexpr OpTable<128> make_cop2_s2() {
    namespace s = opc::cop2::s2;
    OpTable<128> t;
    t.set_bc(s::VADDAbc, Op::VADDAbc);
    t.set_bc(s::VSUBAbc, Op::VSUBAbc);
    t.set_bc(s::VMADDAbc, Op::VMADDAbc);
    t.set_bc(s::VMSUBAbc, Op::VMSUBAbc);
    t.set(s::VITOF0, Op::VITOF0);
    t.set(s::VITOF4, Op::VITOF4);
    t.set(s::VITOF12, Op::VITOF12);
    t.set(s::VITOF15, Op::VITOF15);
    t.set(s::VFTOI0, Op::VFTOI0);
    t.set(s::VFTOI4, Op::VFTOI4);
    t.set(s::VFTOI12, Op::VFTOI12);
    t.set(s::VFTOI15, Op::VFTOI15);
    t.set_bc(s::VMULAbc, Op::VMULAbc);
    t.set(s::VMULAq, Op::VMULAq);
    t.set(s::VABS, Op::VABS);
    t.set(s::VMULAi, Op::VMULAi);
    t.set(s::VCLIP, Op::VCLIP);
    t.set(s::VADDAq, Op::VADDAq);
    t.set(s::VMADDAq, Op::VMADDAq);
    t.set(s::VADDAi, Op::VADDAi);
    t.set(s::VMADDAi, Op::VMADDAi);
    t.set(s::VSUBAq, Op::VSUBAq);
    t.set(s::VMSUBAq, Op::VMSUBAq);
    t.set(s::VSUBAi, Op::VSUBAi);
    t.set(s::VMSUBAi, Op::VMSUBAi);
    t.set(s::VADDA, Op::VADDA);
    t.set(s::VMADDA, Op::VMADDA);
    t.set(s::VMULA, Op::VMULA);
    t.set(s::VSUBA, Op::VSUBA);
    t.set(s::VMSUBA, Op::VMSUBA);
    t.set(s::VOPMULA, Op::VOPMULA);
    t.set(s::VNOP, Op::VNOP);
    t.set(s::VMOVE, Op::VMOVE);
    t.set(s::VMR32, Op::VMR32);
    t.set(s::VLQI, Op::VLQI);
    t.set(s::VSQI, Op::VSQI);
    t.set(s::VLQD, Op::VLQD);
    t.set(s::VSQD, Op::VSQD);
    t.set(s::VDIV, Op::VDIV);
    t.set(s::VSQRT, Op::VSQRT);
    t.set(s::VRSQRT, Op::VRSQRT);
    t.set(s::VWAITQ, Op::VWAITQ);
    t.set(s::VMTIR, Op::VMTIR);
    t.set(s::VMFIR, Op::VMFIR);
    t.set(s::VILWR, Op::VILWR);
    t.set(s::VISWR, Op::VISWR);
    t.set(s::VRNEXT, Op::VRNEXT);
    t.set(s::VRGET, Op::VRGET);
    t.set(s::VRINIT, Op::VRINIT);
    t.set(s::VRXOR, Op::VRXOR);
    return t;
}

constexpr OpTable<64> make_mmi() {
    namespace m = opc::mmi;
    OpTable<64> t;
    t.set(m::MADD, Op::MADD);
    t.set(m::MADDU, Op::MADDU);
    t.set(m::PLZCW, Op::PLZCW);
    t.set(m::MFHI1, Op::MFHI1);
    t.set(m::MTHI1, Op::MTHI1);
    t.set(m::MFLO1, Op::MFLO1);
    t.set(m::MTLO1, Op::MTLO1);
    t.set(m::MULT1, Op::MULT1);
    t.set(m::MULTU1, Op::MULTU1);
    t.set(m::DIV1, Op::DIV1);
    t.set(m::DIVU1, Op::DIVU1);
    t.set(m::MADD1, Op::MADD1);
    t.set(m::MADDU1, Op::MADDU1);
    t.set(m::PSLLH, Op::PSLLH);
    t.set(m::PSRLH, Op::PSRLH);
    t.set(m::PSRAH, Op::PSRAH);
    t.set(m::PSLLW, Op::PSLLW);
    t.set(m::PSRLW, Op::PSRLW);
    t.set(m::PSRAW, Op::PSRAW);
    // MMI0..3, PMFHL, PMTHL are sub-decoded on the sa field in classify().
    return t;
}

constexpr OpTable<32> make_mmi0() {
    namespace m = opc::mmi::mmi0;
    OpTable<32> t;
    t.set(m::PADDW, Op::PADDW);
    t.set(m::PSUBW, Op::PSUBW);
    t.set(m::PCGTW, Op::PCGTW);
    t.set(m::PMAXW, Op::PMAXW);
    t.set(m::PADDH, Op::PADDH);
    t.set(m::PSUBH, Op::PSUBH);
    t.set(m::PCGTH, Op::PCGTH);
    t.set(m::PMAXH, Op::PMAXH);
    t.set(m::PADDB, Op::PADDB);
    t.set(m::PSUBB, Op::PSUBB);
    t.set(m::PCGTB, Op::PCGTB);
    t.set(m::PADDSW, Op::PADDSW);
    t.set(m::PSUBSW, Op::PSUBSW);
    t.set(m::PEXTLW, Op::PEXTLW);
    t.set(m::PPACW, Op::PPACW);
    t.set(m::PADDSH, Op::PADDSH);
    t.set(m::PSUBSH, Op::PSUBSH);
    t.set(m::PEXTLH, Op::PEXTLH);
    t.set(m::PPACH, Op::PPACH);
    t.set(m::PADDSB, Op::PADDSB);
    t.set(m::PSUBSB, Op::PSUBSB);
    t.set(m::PEXTLB, Op::PEXTLB);
    t.set(m::PPACB, Op::PPACB);
    t.set(m::PEXT5, Op::PEXT5);
    t.set(m::PPAC5, Op::PPAC5);
    return t;
}

constexpr OpTable<32> make_mmi1() {
    namespace m = opc::mmi::mmi1;
    OpTable<32> t;
    t.set(m::PABSW, Op::PABSW);
    t.set(m::PCEQW, Op::PCEQW);
    t.set(m::PMINW, Op::PMINW);
    t.set(m::PADSBH, Op::PADSBH);
    t.set(m::PABSH, Op::PABSH);
    t.set(m::PCEQH, Op::PCEQH);
    t.set(m::PMINH, Op::PMINH);
    t.set(m::PCEQB, Op::PCEQB);
    t.set(m::PADDUW, Op::PADDUW);
    t.set(m::PSUBUW, Op::PSUBUW);
    t.set(m::PEXTUW, Op::PEXTUW);
    t.set(m::PADDUH, Op::PADDUH);
    t.set(m::PSUBUH, Op::PSUBUH);
    t.set(m::PEXTUH, Op::PEXTUH);
    t.set(m::PADDUB, Op::PADDUB);
    t.set(m::PSUBUB, Op::PSUBUB);
    t.set(m::PEXTUB, Op::PEXTUB);
    t.set(m::QFSRV, Op::QFSRV);
    return t;
}

constexpr OpTable<32> make_mmi2() {
    namespace m = opc::mmi::mmi2;
    OpTable<32> t;
    t.set(m::PMADDW, Op::PMADDW);
    t.set(m::PSLLVW, Op::PSLLVW);
    t.set(m::PSRLVW, Op::PSRLVW);
    t.set(m::PMSUBW, Op::PMSUBW);
    t.set(m::PMFHI, Op::PMFHI);
    t.set(m::PMFLO, Op::PMFLO);
    t.set(m::PINTH, Op::PINTH);
    t.set(m::PMULTW, Op::PMULTW);
    t.set(m::PDIVW, Op::PDIVW);
    t.set(m::PCPYLD, Op::PCPYLD);
    t.set(m::PMADDH, Op::PMADDH);
    t.set(m::PHMADH, Op::PHMADH);
    t.set(m::PAND, Op::PAND);
    t.set(m::PXOR, Op::PXOR);
    t.set(m::PMSUBH, Op::PMSUBH);
    t.set(m::PHMSBH, Op::PHMSBH);
    t.set(m::PEXEH, Op::PEXEH);
    t.set(m::PREVH, Op::PREVH);
    t.set(m::PMULTH, Op::PMULTH);
    t.set(m::PDIVBW, Op::PDIVBW);
    t.set(m::PEXEW, Op::PEXEW);
    t.set(m::PROT3W, Op::PROT3W);
    return t;
}

constexpr OpTable<32> make_mmi3() {
    namespace m = opc::mmi::mmi3;
    OpTable<32> t;
    t.set(m::PMADDUW, Op::PMADDUW);
    t.set(m::PSRAVW, Op::PSRAVW);
    t.set(m::PMTHI, Op::PMTHI);
    t.set(m::PMTLO, Op::PMTLO);
    t.set(m::PINTEH, Op::PINTEH);
    t.set(m::PMULTUW, Op::PMULTUW);
    t.set(m::PDIVUW, Op::PDIVUW);
    t.set(m::PCPYUD, Op::PCPYUD);
    t.set(m::POR, Op::POR);
    t.set(m::PNOR, Op::PNOR);
    t.set(m::PEXCH, Op::PEXCH);
    t.set(m::PCPYH, Op::PCPYH);
    t.set(m::PEXCW, Op::PEXCW);
    return t;
}

constexpr OpTable<64> kMain = make_main();
constexpr OpTable<64> kSpecial = make_special();
constexpr OpTable<32> kRegimm = make_regimm();
constexpr OpTable<64> kCop0Co = make_cop0_co();
constexpr OpTable<64> kCop1S = make_cop1_s();
constexpr OpTable<64> kCop2S1 = make_cop2_s1();
constexpr OpTable<128> kCop2S2 = make_cop2_s2();
constexpr OpTable<64> kMmi = make_mmi();
constexpr OpTable<32> kMmi0 = make_mmi0();
constexpr OpTable<32> kMmi1 = make_mmi1();
constexpr OpTable<32> kMmi2 = make_mmi2();
constexpr OpTable<32> kMmi3 = make_mmi3();

// BCz condition (rt field): 0 F, 1 T, 2 FL, 3 TL. The R5900 has a single condition bit per
// coprocessor, so rt 4..31 is not a valid encoding.
constexpr Op kBc0[4] = {Op::BC0F, Op::BC0T, Op::BC0FL, Op::BC0TL};
constexpr Op kBc1[4] = {Op::BC1F, Op::BC1T, Op::BC1FL, Op::BC1TL};
constexpr Op kBc2[4] = {Op::BC2F, Op::BC2T, Op::BC2FL, Op::BC2TL};

Op classify(u32 w) {
    const u32 o = mips::op(w);
    const u32 fn = mips::funct(w);
    const u32 rs_ = mips::rs(w);
    const u32 rt_ = mips::rt(w);
    const u32 sa_ = mips::sa(w);
    switch (o) {
    case opc::SPECIAL:
        return kSpecial.e[fn];
    case opc::REGIMM:
        return kRegimm.e[rt_];
    case opc::COP0:
        switch (rs_) {
        case opc::cop0::MFC0:
            return Op::MFC0;
        case opc::cop0::MTC0:
            return Op::MTC0;
        case opc::cop0::BC0:
            return rt_ < 4 ? kBc0[rt_] : Op::Invalid;
        default:
            // CO bit (25) set: the function field selects the TLB/ERET/EI/DI op.
            return (rs_ & opc::cop0::CO) ? kCop0Co.e[fn] : Op::Invalid;
        }
    case opc::COP1:
        switch (rs_) {
        case opc::cop1::MFC1:
            return Op::MFC1;
        case opc::cop1::CFC1:
            return Op::CFC1;
        case opc::cop1::MTC1:
            return Op::MTC1;
        case opc::cop1::CTC1:
            return Op::CTC1;
        case opc::cop1::BC1:
            return rt_ < 4 ? kBc1[rt_] : Op::Invalid;
        case opc::cop1::S:
            return kCop1S.e[fn];
        case opc::cop1::W:
            return fn == opc::cop1::w::CVT_S ? Op::CVT_S_W : Op::Invalid;
        default:
            return Op::Invalid;
        }
    case opc::COP2:
        switch (rs_) {
        case opc::cop2::QMFC2:
            return Op::QMFC2;
        case opc::cop2::CFC2:
            return Op::CFC2;
        case opc::cop2::QMTC2:
            return Op::QMTC2;
        case opc::cop2::CTC2:
            return Op::CTC2;
        case opc::cop2::BC2:
            return rt_ < 4 ? kBc2[rt_] : Op::Invalid;
        default:
            if (rs_ & opc::cop2::SPECIAL_MIN) {
                return fn >= opc::cop2::s1::SPECIAL2_MIN ? kCop2S2.e[opc::special2_index(w)]
                                                         : kCop2S1.e[fn];
            }
            return Op::Invalid;
        }
    case opc::MMI:
        switch (fn) {
        case opc::mmi::MMI0:
            return kMmi0.e[sa_];
        case opc::mmi::MMI1:
            return kMmi1.e[sa_];
        case opc::mmi::MMI2:
            return kMmi2.e[sa_];
        case opc::mmi::MMI3:
            return kMmi3.e[sa_];
        case opc::mmi::PMFHL:
            switch (sa_) {
            case opc::mmi::pmfhl::LW:
                return Op::PMFHL_LW;
            case opc::mmi::pmfhl::UW:
                return Op::PMFHL_UW;
            case opc::mmi::pmfhl::SLW:
                return Op::PMFHL_SLW;
            case opc::mmi::pmfhl::LH:
                return Op::PMFHL_LH;
            case opc::mmi::pmfhl::SH:
                return Op::PMFHL_SH;
            default:
                return Op::Invalid;
            }
        case opc::mmi::PMTHL:
            return sa_ == opc::mmi::pmfhl::LW ? Op::PMTHL_LW : Op::Invalid;
        default:
            return kMmi.e[fn];
        }
    default:
        return kMain.e[o];
    }
}

constexpr bool in_table(Op op) {
    return static_cast<std::size_t>(op) < kCount;
}

}  // namespace

const char* mnemonic(Op op) {
    if (in_table(op)) return kMnemonic[static_cast<std::size_t>(op)];
    return op == Op::Invalid ? "<invalid>" : "";
}

Form form(Op op) {
    return in_table(op) ? kForm[static_cast<std::size_t>(op)] : Form::None;
}

Group group(Op op) {
    return in_table(op) ? kGroup[static_cast<std::size_t>(op)] : Group::Invalid;
}

u8 cycles(Op op) {
    return in_table(op) ? kCycles[static_cast<std::size_t>(op)] : 0;
}

bool is_control_flow(Op op) {
    switch (group(op)) {
    case Group::Branch:
    case Group::BranchLikely:
    case Group::Jump:
    case Group::JumpIndirect:
        return true;
    default:
        return op == Op::ERET;
    }
}

u32 branch_target(u32 pc, const Decoded& d) {
    switch (d.group) {
    case Group::Branch:
    case Group::BranchLikely:
        // pc-relative to the delay slot; the offset is in words. Unsigned arithmetic wraps
        // exactly like the 32-bit program counter.
        return pc + 4u + static_cast<u32>(d.imm) * 4u;
    case Group::Jump:
        return ((pc + 4u) & 0xF0000000u) | (d.target << 2);
    default:
        return 0;
    }
}

Decoded decode(u32 w) {
    Decoded d;
    d.word = w;
    d.rs = static_cast<u8>(mips::rs(w));
    d.rt = static_cast<u8>(mips::rt(w));
    d.rd = static_cast<u8>(mips::rd(w));
    d.sa = static_cast<u8>(mips::sa(w));
    d.fs = d.rd;
    d.ft = d.rt;
    d.fd = d.sa;
    d.dest = static_cast<u8>(opc::vdest(w));
    d.bc = static_cast<u8>(opc::vbc(w));
    d.fsf = static_cast<u8>((w >> 21) & 3u);
    d.ftf = static_cast<u8>((w >> 23) & 3u);
    d.interlock = (w & opc::cop2::INTERLOCK) != 0;

    d.op = classify(w);
    d.form = form(d.op);
    d.group = group(d.op);
    d.cycles = cycles(d.op);

    switch (d.form) {
    case Form::RtRsImm:
    case Form::RtImm:
    case Form::RsRtOff:
    case Form::RsOff:
    case Form::Off:
    case Form::RtBaseOff:
    case Form::FtBaseOff:
    case Form::HintBaseOff:
    case Form::RsImm:
        d.imm = mips::simm(w);
        break;
    case Form::RtRsUImm:
        d.imm = static_cast<s32>(mips::imm(w));
        break;
    case Form::VItIsImm5: {
        s32 v = static_cast<s32>(d.sa);
        if (v & 0x10) v -= 32;
        d.imm = v;
        break;
    }
    case Form::VImm15:
        d.imm = static_cast<s32>((w >> 6) & 0x7FFFu);
        break;
    case Form::Target26:
        d.target = mips::target(w);
        break;
    case Form::RsRtCode:
        d.code = (w >> 6) & 0x3FFu;
        break;
    case Form::Code20:
        d.code = mips::break_code(w);
        break;
    default:
        break;
    }

    d.is_branch = d.group == Group::Branch || d.group == Group::BranchLikely;
    d.is_likely = d.group == Group::BranchLikely;
    d.has_delay_slot = d.is_branch || d.group == Group::Jump || d.group == Group::JumpIndirect;

    u8 dst = 0;
    switch (d.form) {
    case Form::RdRsRt:
    case Form::RdRtRs:
    case Form::RdRtSa:
    case Form::RdRs:
    case Form::RdRt:
    case Form::Rd:
        dst = d.rd;
        break;
    case Form::RtRsImm:
    case Form::RtRsUImm:
    case Form::RtImm:
        dst = d.rt;
        break;
    case Form::RtBaseOff:
        dst = d.group == Group::Load ? d.rt : 0;
        break;
    case Form::RtCop:
        dst = d.op == Op::MFC0 ? d.rt : 0;
        break;
    case Form::RtFs:
        dst = (d.op == Op::MFC1 || d.op == Op::CFC1) ? d.rt : 0;
        break;
    case Form::RtVf:
        dst = (d.op == Op::QMFC2 || d.op == Op::CFC2) ? d.rt : 0;
        break;
    case Form::Target26:
        dst = d.op == Op::JAL ? mips::kRa : 0;
        break;
    case Form::RsOff:
        dst = (d.op == Op::BLTZAL || d.op == Op::BGEZAL || d.op == Op::BLTZALL ||
               d.op == Op::BGEZALL)
                  ? mips::kRa
                  : 0;
        break;
    default:
        break;
    }
    d.gpr_written = dst;
    d.writes_gpr = dst != 0;
    return d;
}

}  // namespace recomp::r5900
