// Stage 4 (emit) tests: the golden TU for hello_sym's main, a synthetic function with every
// terminator kind, the not-liftable skip path, a host-compiler syntax/semantics check of the
// complete emitted hello gen/ tree, and byte-for-byte determinism.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "emit/emit.h"
#include "ingest/ingest.h"
#include "lift/ir.h"
#include "lift/r5900/ee_decode.h"
#include "lift/r5900/lift.h"
#include "support/asm.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::ir;
using recomp::emit::EmitOptions;
using recomp::emit::EmitResult;
using recomp::r5900::lift;
using recomp::test::mk_itype;
using recomp::test::mk_jtype;
using recomp::test::mk_rtype;

namespace {

namespace fs = std::filesystem;

constexpr u32 kNop = 0u;
constexpr u32 kZero = 0, kV0 = 2, kA0 = 4, kA1 = 5, kT9 = 25, kRa = 31;

constexpr u32 addiu(u32 rt, u32 rs, s32 imm) { return mk_itype(9, rs, rt, imm); }
constexpr u32 beq(u32 rs, u32 rt, s32 off) { return mk_itype(4, rs, rt, off); }
constexpr u32 beql(u32 rs, u32 rt, s32 off) { return mk_itype(20, rs, rt, off); }
constexpr u32 j(u32 addr) { return mk_jtype(2, addr >> 2); }
constexpr u32 jal(u32 addr) { return mk_jtype(3, addr >> 2); }
constexpr u32 jr(u32 rs) { return mk_rtype(0, rs, 0, 0, 0, 8); }
constexpr u32 jalr(u32 rd, u32 rs) { return mk_rtype(0, rs, 0, rd, 0, 9); }
constexpr u32 syscall_word() { return mk_rtype(0, 0, 0, 0, 0, 12); }
constexpr u32 teq(u32 rs, u32 rt) { return mk_rtype(0, rs, rt, 0, 0, 0x34); }
constexpr u32 sw(u32 rt, u32 base, s32 off) { return mk_itype(43, base, rt, off); }
// vcallms 0x800: starts a VU0 micro program, untranslated until M5 (was vadd.xyzw until COP2
// macro mode landed in M1.7, add.s until COP1 landed in M1.5; those are translated now, see
// vu0_macro_test.cpp). op 0x12 | rs 0x10 | imm15 0x100 in bits 20..6 | funct 0x38 (GNU as).
constexpr u32 kVcallms = 0x4A004038u;
constexpr u32 kDmult = 0x0000001Cu;  // SPECIAL funct 0x1C: absent on the R5900 -> Op::Invalid

std::string read_file(const fs::path& path) {
    std::string out;
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return out;
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

bool write_file(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

Image make_image(u32 vaddr, const std::vector<u32>& words) {
    Image img;
    img.title = "synthetic";
    Segment seg;
    seg.vaddr = vaddr;
    seg.flags = 5u;  // PF_R | PF_X
    for (const u32 w : words) {
        seg.bytes.push_back(u8(w & 0xFF));
        seg.bytes.push_back(u8((w >> 8) & 0xFF));
        seg.bytes.push_back(u8((w >> 16) & 0xFF));
        seg.bytes.push_back(u8((w >> 24) & 0xFF));
    }
    seg.filesz = u32(seg.bytes.size());
    seg.memsz = seg.filesz;
    img.segments.push_back(std::move(seg));
    img.entry = vaddr;
    return img;
}

IrFunction lift_words(u32 base, const std::vector<u32>& words, const char* name) {
    const Image img = make_image(base, words);
    LiftInput in;
    in.entry = base;
    in.end = base + u32(words.size()) * 4u;
    in.name = name;
    return lift(img, in, LiftOptions{});
}

/// A fresh, empty directory under the system temp dir.
fs::path fresh_temp_dir(const char* tag) {
    static int counter = 0;
    const fs::path dir = fs::temp_directory_path() / ("recomp_emit_test_" + std::string(tag) + "_" + std::to_string(++counter));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

size_t count_of(const std::string& text, const std::string& needle) {
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size())) ++n;
    return n;
}

/// True when `text` hands `pc` over to the interpreter: a `RECOMP_RETURN_TO(ctx, <pc>u);` line
/// directly preceded by `RECOMP_REQUEST_INTERP(ctx);` (Ctx::handover, M1.13).
bool hands_over_at(const std::string& text, u32 pc) {
    char ret[64];
    std::snprintf(ret, sizeof ret, "RECOMP_RETURN_TO(ctx, 0x%08xu);", pc);
    for (size_t pos = text.find(ret); pos != std::string::npos; pos = text.find(ret, pos + 1)) {
        const size_t line_start = text.rfind('\n', pos);
        if (line_start == std::string::npos || line_start == 0) continue;
        const size_t prev_start = text.rfind('\n', line_start - 1);
        const std::string prev = text.substr(prev_start + 1, line_start - prev_start - 1);
        if (prev.find_first_not_of(' ') != std::string::npos &&
            prev.substr(prev.find_first_not_of(' ')) == "RECOMP_REQUEST_INTERP(ctx);") {
            return true;
        }
    }
    return false;
}

/// True when some `RECOMP_RETURN_TO(ctx, <pc>u);` is NOT a hand-over (a plain transfer).
bool plain_return_to(const std::string& text, u32 pc) {
    char ret[64];
    std::snprintf(ret, sizeof ret, "RECOMP_RETURN_TO(ctx, 0x%08xu);", pc);
    const std::string req = "RECOMP_REQUEST_INTERP(ctx);";
    for (size_t pos = text.find(ret); pos != std::string::npos; pos = text.find(ret, pos + 1)) {
        const size_t line_start = text.rfind('\n', pos);
        const size_t prev_start = line_start == std::string::npos || line_start == 0 ? std::string::npos : text.rfind('\n', line_start - 1);
        const std::string prev = prev_start == std::string::npos ? std::string() : text.substr(prev_start + 1, line_start - prev_start - 1);
        if (prev.find(req) == std::string::npos) return true;
    }
    return false;
}

// The synthetic function: every Term kind, at 0x00300000 so it never collides with hello.
constexpr u32 kSynthBase = 0x00300000u;
const std::vector<u32> kEveryTerm = {
    addiu(kV0, kZero, 1),           // 0x300000
    beq(kA0, kZero, 2),             // 0x300004 -> 0x300010 (Branch)
    kNop,                           // 0x300008 (slot)
    addiu(kV0, kV0, 1),             // 0x30000c (Fallthrough)
    beql(kA0, kA1, 1),              // 0x300010 -> 0x300018 (BranchLikely)
    addiu(kV0, kV0, 2),             // 0x300014 (annulled slot)
    j(kSynthBase + 0x24),           // 0x300018 (Jump)
    sw(kV0, kA0, 8),                // 0x30001c (slot: a store, exit check)
    syscall_word(),                 // 0x300020 (Syscall)
    teq(kA0, kA1),                  // 0x300024 (Trap)
    jal(kSynthBase + 0x40),         // 0x300028 (Call)
    kNop,                           // 0x30002c
    jalr(kRa, kT9),                 // 0x300030 (CallIndirect)
    kNop,                           // 0x300034
    kVcallms,                       // 0x300038 (Unimplemented: VU0 micro start)
    kDmult,                         // 0x30003c (Invalid)
    jr(kT9),                        // 0x300040 (JumpIndirect)
    addiu(kZero, kZero, 5),         // 0x300044 (slot; write to $zero)
    jr(kRa),                        // 0x300048 (Return)
    kNop,                           // 0x30004c
};

// The rest of the integer ISA (everything hello does not use), one instruction of each kind, so
// the host-compiler check covers every translation shape. Encodings via ee_decode.h's tables.
namespace opc = ps2::ee::opc;
constexpr u32 R(u32 fn, u32 rd, u32 rs, u32 rt) { return mk_rtype(opc::SPECIAL, rs, rt, rd, 0, fn); }
constexpr u32 SH(u32 fn, u32 rd, u32 rt, u32 sa) { return mk_rtype(opc::SPECIAL, 0, rt, rd, sa, fn); }
constexpr u32 I(u32 op, u32 rt, u32 rs, s32 imm) { return mk_itype(op, rs, rt, imm); }
constexpr u32 M(u32 op, u32 rt, u32 base, s32 off) { return mk_itype(op, base, rt, off); }
constexpr u32 B(u32 op, u32 rs, u32 rt, s32 off) { return mk_itype(op, rs, rt, off); }
constexpr u32 RI(u32 sub, u32 rs, s32 imm) { return mk_itype(opc::REGIMM, rs, sub, imm); }
constexpr u32 MMI(u32 fn, u32 rd, u32 rs, u32 rt) { return mk_rtype(opc::MMI, rs, rt, rd, 0, fn); }
constexpr u32 MFC0(u32 rt, u32 reg) { return mk_rtype(opc::COP0, opc::cop0::MFC0, rt, reg, 0, 0); }
constexpr u32 MTC0(u32 rt, u32 reg) { return mk_rtype(opc::COP0, opc::cop0::MTC0, rt, reg, 0, 0); }
constexpr u32 CO(u32 fn) { return mk_rtype(opc::COP0, opc::cop0::CO, 0, 0, 0, fn); }
constexpr u32 kBc0f = mk_itype(opc::COP0, opc::cop0::BC0, opc::cop0::BC0F, 1);

struct EveryOp {
    std::vector<u32> words;
    u32 pc_mfc0_bad = 0;   // mfc0 of an unmodelled register: mid-block hand-over
    u32 pc_tlbwi = 0;      // TLB op: mid-block hand-over
    u32 pc_bc0f = 0;       // COP0 branch: translated, CPCOND0 via ps2::dmac::cpcond0 (M3.6c)
    u32 pc_jr_bad_slot = 0;  // jr whose slot hands over: hand-over at the jr
    u32 pc_trap_fold = 0;  // teq $a0,$a0: condition folds to true
};

EveryOp every_op(u32 base) {
    namespace sp = opc::special;
    namespace ri = opc::regimm;
    namespace mmi = opc::mmi;
    namespace co = opc::cop0::co;
    EveryOp e;
    auto at = [&]() { return base + u32(e.words.size()) * 4u; };
    auto add = [&](u32 w) { e.words.push_back(w); };
    for (const u32 w : {
             R(sp::ADD, 2, 4, 5), R(sp::SUB, 2, 4, 5), I(opc::ADDI, 2, 4, -1), I(opc::SLTI, 2, 4, -1),
             I(opc::SLTIU, 2, 4, -1), I(opc::XORI, 2, 4, 0xFF), R(sp::SLT, 2, 4, 5), R(sp::AND, 2, 4, 5),
             R(sp::XOR, 2, 4, 5), R(sp::NOR, 2, 4, 5), R(sp::MOVZ, 2, 4, 5), R(sp::MOVN, 2, 4, 5),
             R(sp::MOVZ, 2, 4, 0), R(sp::MOVN, 2, 4, 0), R(sp::MOVZ, 0, 4, 5), R(sp::MFSA, 2, 0, 0),
             R(sp::MTSA, 0, 4, 0), RI(ri::MTSAB, 4, 3), RI(ri::MTSAH, 4, -2), R(sp::DADD, 2, 4, 5),
             R(sp::DSUBU, 2, 4, 5), I(opc::DADDIU, 2, 4, -8), I(opc::DADDI, 2, 4, 8), SH(sp::SRL, 2, 4, 3),
             SH(sp::SRA, 2, 4, 3), R(sp::SLLV, 2, 5, 4), R(sp::SRAV, 2, 5, 4), SH(sp::DSLL, 2, 4, 3),
             SH(sp::DSRL, 2, 4, 3), SH(sp::DSRA, 2, 4, 3), SH(sp::DSLL32, 2, 4, 3), SH(sp::DSRL32, 2, 4, 3),
             SH(sp::DSRA32, 2, 4, 3), R(sp::DSLLV, 2, 5, 4), R(sp::DSRLV, 2, 5, 4), R(sp::DSRAV, 2, 5, 4),
             R(sp::MULT, 2, 4, 5), R(sp::MULTU, 0, 4, 5), R(sp::DIV, 0, 4, 5), R(sp::DIVU, 0, 4, 5),
             R(sp::MFHI, 2, 0, 0), R(sp::MFLO, 2, 0, 0), R(sp::MTHI, 0, 4, 0), R(sp::MTLO, 0, 4, 0),
             MMI(mmi::MADD, 2, 4, 5), MMI(mmi::MADDU, 0, 4, 5), MMI(mmi::MULT1, 2, 4, 5), MMI(mmi::MULTU1, 0, 4, 5),
             MMI(mmi::DIV1, 0, 4, 5), MMI(mmi::DIVU1, 0, 4, 5), MMI(mmi::MADD1, 2, 4, 5), MMI(mmi::MADDU1, 0, 4, 5),
             MMI(mmi::MFHI1, 2, 0, 0), MMI(mmi::MFLO1, 2, 0, 0), MMI(mmi::MTHI1, 0, 4, 0), MMI(mmi::MTLO1, 0, 4, 0),
             M(opc::LB, 2, 4, 1), M(opc::LH, 2, 4, 2), M(opc::LHU, 2, 4, 2), M(opc::LWU, 2, 4, 4), M(opc::LD, 2, 4, 8),
             M(opc::LQ, 2, 4, 16), M(opc::LWL, 2, 4, 1), M(opc::LWR, 2, 4, 2), M(opc::LDL, 2, 4, 3),
             M(opc::LDR, 2, 4, 5), M(opc::LW, 0, 4, 0), M(opc::LWL, 0, 4, 0), M(opc::LDR, 0, 4, 0), M(opc::LQ, 0, 4, 0),
             M(opc::SH, 2, 4, 2), M(opc::SQ, 2, 4, 16), M(opc::SWL, 2, 4, 1), M(opc::SWR, 2, 4, 2),
             M(opc::SDL, 2, 4, 3), M(opc::SDR, 2, 4, 5), M(opc::SB, 0, 4, 0), M(opc::SQ, 0, 4, 0),
             MFC0(2, 12), MTC0(2, 12), MFC0(2, 9), MTC0(2, 14), MFC0(0, 13), CO(co::EI), CO(co::DI),
             mk_itype(opc::CACHE, 4, 0x14, 0), mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::SYNC),
             mk_itype(opc::PREF, 4, 0, 0),
             B(opc::BLEZ, 4, 0, 1), kNop, B(opc::BGTZ, 4, 0, 1), kNop, RI(ri::BLTZ, 4, 1), kNop, RI(ri::BGEZ, 4, 1), kNop,
             RI(ri::BLTZAL, 4, 1), kNop, RI(ri::BGEZAL, 4, 1), kNop,
             B(opc::BNEL, 4, 5, 1), addiu(kV0, kV0, 1), RI(ri::BLTZL, 4, 1), addiu(kV0, kV0, 1),
             RI(ri::BGEZALL, 4, 1), addiu(kV0, kV0, 1), B(opc::BLEZL, 4, 0, 1), addiu(kV0, kV0, 1),
             RI(ri::BLTZALL, 4, 1), addiu(kV0, kV0, 1), B(opc::BGTZL, 4, 0, 1), addiu(kV0, kV0, 1),
             B(opc::BEQ, 4, 4, 1), kNop, B(opc::BNE, 4, 4, 1), kNop, B(opc::BLEZ, 0, 0, 1), kNop,
             B(opc::BEQL, 4, 4, 1), sw(kV0, kA0, 0),
             R(sp::TGE, 0, 4, 5), R(sp::TGEU, 0, 4, 5), R(sp::TLT, 0, 4, 5), R(sp::TLTU, 0, 4, 5), R(sp::TNE, 0, 4, 5),
             RI(ri::TGEI, 4, -1), RI(ri::TGEIU, 4, 1), RI(ri::TLTI, 4, 1), RI(ri::TLTIU, 4, 1), RI(ri::TEQI, 4, 1),
             RI(ri::TNEI, 4, 1), RI(ri::TGEI, 0, 1), RI(ri::TNEI, 0, 0),
             mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK),
         }) {
        add(w);
    }
    e.pc_trap_fold = at();
    add(R(sp::TEQ, 0, 4, 4));
    // Each hand-over case in a block of its own (BREAK ends a block) so every one is emitted.
    e.pc_mfc0_bad = at();
    add(MFC0(2, 7));  // $7 is reserved: not modelled (ops::cop0_modelled)
    add(addiu(kV0, kV0, 1));  // unreachable natively: the interpreter runs it
    add(mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK));
    e.pc_tlbwi = at();
    add(CO(co::TLBWI));
    add(addiu(kV0, kV0, 1));
    add(mk_rtype(opc::SPECIAL, 0, 0, 0, 0, sp::BREAK));
    e.pc_bc0f = at();
    add(kBc0f);
    add(kNop);
    e.pc_jr_bad_slot = at();
    add(jr(kRa));
    add(MTC0(2, 7));  // slot hands over -> the pair runs in the interpreter from the jr
    add(addiu(kV0, kZero, 1));
    add(jr(kRa));
    add(kNop);
    return e;
}

/// Lifts hello_sym.elf's `main` with no block list (the lift computes the split).
IrFunction lift_hello_main(const Image& img) {
    const auto sym = std::find_if(img.symtab.begin(), img.symtab.end(), [](const Symbol& s) { return s.name == "main"; });
    REQUIRE(sym != img.symtab.end());
    CHECK(sym->addr == 0x00100068u);
    CHECK(sym->addr + sym->size == 0x001004fcu);
    LiftInput in;
    in.entry = sym->addr;
    in.end = sym->addr + sym->size;
    in.name = sym->name;
    return lift(img, in, LiftOptions{});
}

/// Every FUNC symbol of an unstripped image, lifted (aliases at one address collapse to the first).
std::vector<IrFunction> lift_all_symbols(const Image& img) {
    std::vector<IrFunction> fns;
    u32 last = 0xFFFFFFFFu;
    for (const Symbol& s : img.symtab) {
        if (!s.func || s.size == 0 || s.addr == last) continue;
        last = s.addr;
        LiftInput in;
        in.entry = s.addr;
        in.end = s.addr + s.size;
        in.name = s.name;
        fns.push_back(lift(img, in, LiftOptions{}));
    }
    return fns;
}

}  // namespace

TEST_CASE("emit: hello_sym main matches the golden TU byte for byte") {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello_sym.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    const IrFunction fn = lift_hello_main(r.image);
    REQUIRE(fn.liftable);

    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());
    const fs::path golden_path = RECOMP_SOURCE_DIR / "tests" / "golden" / "emit" / "hello_main.cpp.golden";
    const std::string golden = read_file(golden_path);
    if (text != golden) {
        // Leave the actual output next to the golden for review; the check below fails.
        write_file(golden_path.string() + ".actual", text);
    }
    REQUIRE_MESSAGE(!golden.empty(), ("missing golden " + golden_path.string()));
    CHECK_MESSAGE(text == golden, ("emitted text differs from " + golden_path.string() + " (see .actual)"));

    // Structure sanity independent of the golden.
    CHECK(text.find("extern \"C\" void fn_00100068(rt::Ctx* ctx)") != std::string::npos);
    CHECK(count_of(text, "case 0x") == fn.blocks.size());
    for (const IrBlock& b : fn.blocks) {
        char label[32];
        std::snprintf(label, sizeof label, "B_%08x:", b.start);
        CHECK(text.find(label) != std::string::npos);
    }
    CHECK(text.find("ctx->gpr[0].d[0] =") == std::string::npos);
    CHECK(text.find("RECOMP_BLOCK_CYCLES(ctx, ") != std::string::npos);
}

TEST_CASE("emit: a synthetic function with every Term kind renders each transfer") {
    const IrFunction fn = lift_words(kSynthBase, kEveryTerm, "every_term");
    REQUIRE(fn.liftable);
    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());

    // Branch: condition before the slot, goto to the in-function target, fallthrough after.
    CHECK(text.find("const bool cond = ctx->gpr[4].d[0] == 0ull;") != std::string::npos);
    CHECK(text.find("goto B_00300010;") != std::string::npos);
    CHECK(text.find("goto B_0030000c;") != std::string::npos);
    // BranchLikely: slot only inside the taken path, annul comment on the other.
    CHECK(text.find("const bool cond = ctx->gpr[4].d[0] == ctx->gpr[5].d[0];") != std::string::npos);
    CHECK(text.find("not taken: the delay slot is annulled") != std::string::npos);
    // Jump in-function -> goto; the store in its slot carries an exit check with the static next pc.
    CHECK(text.find("goto B_00300024;") != std::string::npos);
    CHECK(text.find("rt::mem_write32(ctx, ea, u32(ctx->gpr[2].d[0]), 2u);") != std::string::npos);  // + cycles so far (#61)
    // exit port, or an event due inside the block (its span: the slot pair, 2 cycles; #61, #68)
    CHECK(text.find("if (ctx->exited || ctx->cycles + 2u > ctx->next_event) {") != std::string::npos);
    CHECK(text.find("RECOMP_RETURN_TO(ctx, 0x00300024u);") != std::string::npos);
    // Syscall: hand over at the syscall's own pc (with Ctx::handover set, M1.13).
    CHECK(text.find("RECOMP_RETURN_TO(ctx, 0x00300020u);") != std::string::npos);
    CHECK(hands_over_at(text, 0x00300020u));
    CHECK_FALSE(plain_return_to(text, 0x00300020u));
    // Trap: conditional hand-over at the trap pc, then fall through.
    CHECK(text.find("RECOMP_RETURN_TO(ctx, 0x00300024u);") != std::string::npos);
    CHECK(hands_over_at(text, 0x00300024u));
    // Call: link then return to the dispatcher with the callee's address.
    CHECK(text.find("ctx->gpr[31].d[0] = 0x00300030ull;") != std::string::npos);
    CHECK(text.find("RECOMP_RETURN_TO(ctx, 0x00300040u);") != std::string::npos);
    // CallIndirect: target read before the link write.
    CHECK(text.find("const u32 target = u32(ctx->gpr[25].d[0]);  // read before the link write") != std::string::npos);
    CHECK(text.find("ctx->gpr[31].d[0] = 0x00300038ull;") != std::string::npos);
    CHECK(text.find("RECOMP_RETURN_TO(ctx, target);") != std::string::npos);
    // Unimplemented (VCALLMS) and Invalid: hand over at those pcs.
    CHECK(text.find("RECOMP_RETURN_TO(ctx, 0x00300038u);") != std::string::npos);
    CHECK(text.find("RECOMP_RETURN_TO(ctx, 0x0030003cu);") != std::string::npos);
    CHECK(hands_over_at(text, 0x00300038u));
    CHECK(hands_over_at(text, 0x0030003cu));
    // JumpIndirect / Return read rs into a local.
    CHECK(text.find("const u32 target = u32(ctx->gpr[31].d[0]);") != std::string::npos);
    // The write to $zero in the jr slot is dropped; no store to gpr[0] anywhere.
    CHECK(text.find("// write to $zero dropped") != std::string::npos);
    CHECK(text.find("ctx->gpr[0].d[0] =") == std::string::npos);
    // One label + one switch case per block; any other entry pc reports and stops (M1.13).
    CHECK(count_of(text, "case 0x") == fn.blocks.size());
    CHECK(count_of(text, "\nB_") == fn.blocks.size());
    CHECK(count_of(text, "RECOMP_BLOCK_GUARD(ctx, ") == fn.blocks.size());  // one per block (#61)
    CHECK(text.find("    default: RECOMP_BAD_ENTRY(ctx, 0x00300000u);") != std::string::npos);
    CHECK(text.find("default: return;") == std::string::npos);
}

TEST_CASE("emit: a hand-over at a pc that is also a block start of the same function (M1.13 livelock shape)") {
    // Translated ee/muldiv hung at 0x11d5ec: a `beqzl` whose likely slot is `break` sits at a
    // block start (it is a branch target), so the emitter hands the pair to the interpreter at
    // that pc. With a plain RECOMP_RETURN_TO the dispatcher found the pc in the table, re-entered
    // this function, which handed over again, forever. The hand-over must set Ctx::handover.
    constexpr u32 kBreakWord = 0x0000000Du;
    const std::vector<u32> words = {
        addiu(kV0, kZero, 1),     // 0x300000
        beq(kA0, kZero, 1),       // 0x300004 -> 0x30000c
        kNop,                     // 0x300008 (slot)
        beql(kA1, kZero, 1),      // 0x30000c block start (branch target): beqzl $a1 -> 0x300014
        kBreakWord,               // 0x300010 likely slot: break (never translated)
        jr(kRa),                  // 0x300014
        kNop,                     // 0x300018
    };
    const IrFunction fn = lift_words(kSynthBase, words, "livelock_shape");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    bool start_at_beql = false;
    for (const IrBlock& b : fn.blocks) start_at_beql = start_at_beql || b.start == 0x0030000cu;
    REQUIRE(start_at_beql);  // the hand-over pc is a dispatch-table entry of this very function
    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());
    CHECK(text.find("case 0x0030000cu: goto B_0030000c;") != std::string::npos);
    CHECK(hands_over_at(text, 0x0030000cu));
    CHECK_FALSE(plain_return_to(text, 0x0030000cu));  // every exit at that pc is a hand-over
    // The runtime side of the same scenario (translated function called again and again) is
    // dispatch_test.cpp "a hand-over at a pc that is also a table entry".
}

TEST_CASE("emit: the rest of the integer ISA translates; unmodelled COP0/TLB and bad slots hand over") {
    constexpr u32 kBase = 0x00400000u;
    const EveryOp e = every_op(kBase);
    const IrFunction fn = lift_words(kBase, e.words, "every_op");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());
    char buf[96];

    // Mid-block hand-overs at exactly the untranslated instruction's pc (Ctx::handover set).
    std::snprintf(buf, sizeof buf, "RECOMP_RETURN_TO(ctx, 0x%08xu);", e.pc_mfc0_bad);
    CHECK(text.find(buf) != std::string::npos);
    CHECK(hands_over_at(text, e.pc_mfc0_bad));
    CHECK(text.find("COP0 register not modelled") != std::string::npos);
    std::snprintf(buf, sizeof buf, "RECOMP_RETURN_TO(ctx, 0x%08xu);", e.pc_tlbwi);
    CHECK(text.find(buf) != std::string::npos);
    CHECK(hands_over_at(text, e.pc_tlbwi));
    // BC0F: a translated branch on CPCOND0, no hand-over at it (M3.6c).
    CHECK(text.find("const bool cond = !ps2::dmac::cpcond0(ctx, 1u);") != std::string::npos);  // + cycles (#61)
    CHECK_FALSE(hands_over_at(text, e.pc_bc0f));
    CHECK(text.find("#include \"ps2/dmac.h\"") != std::string::npos);
    // jr with an untranslated slot: hand over at the jr, before the target read.
    std::snprintf(buf, sizeof buf, "RECOMP_RETURN_TO(ctx, 0x%08xu);", e.pc_jr_bad_slot);
    CHECK(text.find(buf) != std::string::npos);
    CHECK(hands_over_at(text, e.pc_jr_bad_slot));
    CHECK(text.find("delay slot holds an untranslated instruction") != std::string::npos);
    // COP0 goes through the interpreter's helpers, with the block's cycles so far (M1.6).
    CHECK(text.find("ops::cop0_mtc0(ctx, 0x40826000u, u32(ctx->gpr[2].d[0]), ") != std::string::npos);  // Status
    CHECK(text.find("ops::cop0_mtc0(ctx, 0x40827000u, u32(ctx->gpr[2].d[0]), ") != std::string::npos);  // EPC
    CHECK(text.find("ctx->gpr[2].d[0] = ops::sext32(ops::cop0_mfc0(ctx, 0x40024800u, ") != std::string::npos);  // Count
    CHECK(text.find("(void)ops::cop0_mfc0(ctx, 0x40006800u, ") != std::string::npos);  // mfc0 $zero, Cause
    CHECK(text.find("ops::lwr_load(word, ea & 3u, ctx->gpr[2].d[0])") != std::string::npos);
    CHECK(text.find("ops::cop0_ei(ctx);") != std::string::npos);  // EI also re-arms the event poll (M2.2)
    // Folded conditions never compare a register with itself (that would warn under -Werror).
    CHECK(text.find("const bool cond = true;") != std::string::npos);
    CHECK(text.find("const bool cond = false;") != std::string::npos);
    CHECK(text.find("ctx->gpr[4].d[0] == ctx->gpr[4].d[0]") == std::string::npos);
    // Representative shapes.
    CHECK(text.find("ops::div32(u32(ctx->gpr[4].d[0]), u32(ctx->gpr[5].d[0]))") != std::string::npos);
    // MADD accumulator reads: the same ops::madd_acc_word lane helper the interpreter uses (M1.11).
    CHECK(text.find("ops::madd32(ops::madd_acc_word(ctx->hi, 1), ops::madd_acc_word(ctx->lo, 1), ") != std::string::npos);
    CHECK(text.find("ops::madd32(ops::madd_acc_word(ctx->hi, 0), ops::madd_acc_word(ctx->lo, 0), ") != std::string::npos);
    CHECK(text.find("ops::maddu32(ops::madd_acc_word(ctx->hi, 1), ops::madd_acc_word(ctx->lo, 1), ") != std::string::npos);
    CHECK(text.find("ctx->lo.d[1] = m.lo;") != std::string::npos);
    CHECK(text.find("ops::sext32(ops::lwl_merge(word, ea & 3u, u32(ctx->gpr[2].d[0])))") != std::string::npos);
    CHECK(text.find("ops::sdr_merge(ctx->gpr[2].d[0], ea & 7u, mem)") != std::string::npos);
    CHECK(text.find("ctx->sa = ops::mtsah(u32(ctx->gpr[4].d[0]), u32(-2));") != std::string::npos);
    CHECK(text.find("(void)rt::mem_read32(ctx, ea, 235u);") != std::string::npos);  // lw $zero still reads
    CHECK(text.find("ctx->gpr[0].d[0] =") == std::string::npos);
    CHECK(text.find("ctx->gpr[0] =") == std::string::npos);
    CHECK(count_of(text, "case 0x") == fn.blocks.size());
}

TEST_CASE("emit: COP0 incl. MFPS/MTPS/MFPC/MTPC calls the interpreter's helpers with the block cycles so far (M1.6)") {
    // mtps $4,0 ; nop ; mfpc $2,1 ; mfc0 $3,$9 ; mtc0 $3,$11 ; jr $ra ; mfc0 $0,$25 (slot)
    const std::vector<u32> words = {
        mk_rtype(opc::COP0, opc::cop0::MTC0, 4, 25, 0, 0),  // mtps $4, 0
        kNop,
        mk_rtype(opc::COP0, opc::cop0::MFC0, 2, 25, 0, 3),  // mfpc $2, 1
        MFC0(3, 9),                                         // Count
        MTC0(3, 11),                                        // Compare
        jr(kRa),
        mk_rtype(opc::COP0, opc::cop0::MFC0, 5, 25, 0, 1),  // slot: mfpc $5, 0
    };
    const IrFunction fn = lift_words(kSynthBase, words, "cop0_perf");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());
    // `pending` = this block's cycles up to and including the instruction (1 cycle each), which
    // is what ctx->cycles already holds when the interpreter executes the same instruction.
    CHECK(text.find("ops::cop0_mtc0(ctx, 0x4084c800u, u32(ctx->gpr[4].d[0]), 1u);") != std::string::npos);
    CHECK(text.find("ctx->gpr[2].d[0] = ops::sext32(ops::cop0_mfc0(ctx, 0x4002c803u, 3u));") != std::string::npos);
    CHECK(text.find("ctx->gpr[3].d[0] = ops::sext32(ops::cop0_mfc0(ctx, 0x40034800u, 4u));") != std::string::npos);
    CHECK(text.find("ops::cop0_mtc0(ctx, 0x40835800u, u32(ctx->gpr[3].d[0]), 5u);") != std::string::npos);
    // The delay slot runs after the jr: branch + slot cycles.
    CHECK(text.find("ctx->gpr[5].d[0] = ops::sext32(ops::cop0_mfc0(ctx, 0x4005c801u, 7u));") != std::string::npos);
    CHECK(text.find("COP0 register not modelled") == std::string::npos);  // all translated

    // PRId (15) has no model: hand over at that pc.
    const IrFunction prid = lift_words(kSynthBase, {kNop, MFC0(2, 15), jr(kRa), kNop}, "cop0_prid");
    REQUIRE_MESSAGE(prid.liftable, prid.reason);
    const std::string ptext = recomp::emit::emit_function_text(prid);
    CHECK(hands_over_at(ptext, kSynthBase + 4));
    CHECK(ptext.find("COP0 register not modelled") != std::string::npos);
}

TEST_CASE("emit: a function that is not liftable is skipped, not an error") {
    const IrFunction bad = lift_words(kSynthBase, {addiu(kV0, kZero, 1), beq(kA0, kA1, 4), j(kSynthBase + 0x20), kNop, jr(kRa), kNop}, "bad");
    REQUIRE(!bad.liftable);
    CHECK(recomp::emit::emit_function_text(bad).empty());

    const Image img = make_image(kSynthBase, {kNop});
    const fs::path dir = fresh_temp_dir("skip");
    EmitOptions opts;
    opts.out_dir = dir;
    const EmitResult res = recomp::emit::emit(img, {bad}, opts);
    CHECK(res.ok);
    CHECK(res.error.empty());
    REQUIRE(res.tus.size() == 2);  // dispatch_table.cpp + image.cpp only
    CHECK(res.tus[0].filename() == "dispatch_table.cpp");
    CHECK(res.tus[1].filename() == "image.cpp");
    CHECK(res.entries.empty());
    REQUIRE(res.skipped.size() == 1);
    CHECK(res.skipped[0].first == kSynthBase);
    CHECK(res.skipped[0].second.find("branch in delay slot") != std::string::npos);
    CHECK(!fs::exists(dir / "gen" / "fn_00300000.cpp"));
    const std::string table = read_file(dir / "gen" / "dispatch_table.cpp");
    CHECK(table.find("g_recomp_entries = {nullptr, 0u};") != std::string::npos);
    const std::string manifest = read_file(dir / "gen" / "manifest.json");
    CHECK(manifest.find("\"skipped\": [\n    {\"name\": \"bad\"") != std::string::npos);
    CHECK(manifest.find("\"abi_version\": 8") != std::string::npos);  // ABI 8: MMIO pending cycles (M4.5)
    fs::remove_all(dir);
}

TEST_CASE("emit: the emitted hello gen/ tree compiles with the host compiler under -Wall -Wextra -Werror") {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello_sym.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    std::vector<IrFunction> fns = lift_all_symbols(r.image);
    REQUIRE(fns.size() >= 3);
    // Every terminator kind rides along so the compile check covers each transfer shape.
    fns.push_back(lift_words(kSynthBase, kEveryTerm, "every_term"));
    fns.push_back(lift_words(0x00400000u, every_op(0x00400000u).words, "every_op"));

    const fs::path dir = fresh_temp_dir("compile");
    EmitOptions opts;
    opts.out_dir = dir;
    const EmitResult res = recomp::emit::emit(r.image, fns, opts);
    REQUIRE_MESSAGE(res.ok, res.error);
    REQUIRE(res.tus.size() >= 5);
    CHECK(fs::exists(dir / "gen" / "fn_00100068.cpp"));
    CHECK(fs::exists(dir / "gen" / "fn_00300000.cpp"));
    CHECK(fs::exists(dir / "gen" / "manifest.json"));

    // The dispatch table lists every block of every emitted function, sorted, unique.
    size_t blocks = 0;
    for (const IrFunction& f : fns) {
        if (f.liftable) blocks += f.blocks.size();
    }
    CHECK(res.entries.size() == blocks);
    CHECK(std::is_sorted(res.entries.begin(), res.entries.end(),
                         [](const std::pair<u32, std::string>& a, const std::pair<u32, std::string>& b) { return a.first < b.first; }));
    for (size_t i = 1; i < res.entries.size(); ++i) CHECK(res.entries[i - 1].first < res.entries[i].first);
    const std::string table = read_file(dir / "gen" / "dispatch_table.cpp");
    CHECK(count_of(table, "\n    {0x") == res.entries.size());
    const std::string image = read_file(dir / "gen" / "image.cpp");
    CHECK(image.find("recomp::rt::kAbiVersion") != std::string::npos);
    CHECK(image.find("\"hello_sym\"") != std::string::npos);
    CHECK(image.find("0x00100000u,\n") != std::string::npos);  // entry

    const char* cxx_env = std::getenv("CXX");
    const std::string cxx = (cxx_env && *cxx_env) ? cxx_env : "c++";
    const std::string root = RECOMP_SOURCE_DIR.string();
    std::string cmd = cxx + " -std=c++20 -fsyntax-only -Wall -Wextra -Werror -I\"" + root + "/runtime/include\" -I\"" + root +
                      "/platforms/ps2/include\" -I\"" + root + "/src\"";
    for (const fs::path& tu : res.tus) cmd += " \"" + tu.string() + "\"";
    std::fprintf(stderr, "emit_test: %s\n", cmd.c_str());
    const int rc = std::system(cmd.c_str());
    CHECK_MESSAGE(rc == 0, ("host compile of the emitted TUs failed (rc=" + std::to_string(rc) + ")"));
    if (rc == 0) fs::remove_all(dir);
}

TEST_CASE("emit: two emits are byte-identical") {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello_sym.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    std::vector<IrFunction> fns = lift_all_symbols(r.image);
    fns.push_back(lift_words(kSynthBase, kEveryTerm, "every_term"));
    fns.push_back(lift_words(0x00400000u, every_op(0x00400000u).words, "every_op"));

    const fs::path a = fresh_temp_dir("det_a");
    const fs::path b = fresh_temp_dir("det_b");
    EmitOptions oa;
    oa.out_dir = a;
    EmitOptions ob;
    ob.out_dir = b;
    // Reverse order for the second run: the output must not depend on the input order.
    std::vector<IrFunction> reversed(fns.rbegin(), fns.rend());
    const EmitResult ra = recomp::emit::emit(r.image, fns, oa);
    const EmitResult rb = recomp::emit::emit(r.image, reversed, ob);
    REQUIRE(ra.ok);
    REQUIRE(rb.ok);
    REQUIRE(ra.tus.size() == rb.tus.size());
    CHECK(ra.entries == rb.entries);
    for (size_t i = 0; i < ra.tus.size(); ++i) {
        CHECK(ra.tus[i].filename() == rb.tus[i].filename());
        const std::string ta = read_file(ra.tus[i]);
        const std::string tb = read_file(rb.tus[i]);
        CHECK(!ta.empty());
        CHECK(ta == tb);
    }
    CHECK(read_file(a / "gen" / "manifest.json") == read_file(b / "gen" / "manifest.json"));
    CHECK(!read_file(a / "gen" / "manifest.json").empty());
    fs::remove_all(a);
    fs::remove_all(b);
}

TEST_CASE("emit: a re-emit leaves files whose text did not change untouched (M1.9 round reuse)") {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello_sym.elf");
    REQUIRE_MESSAGE(r.ok, r.error);
    std::vector<IrFunction> fns = lift_all_symbols(r.image);
    fns.push_back(lift_words(kSynthBase, kEveryTerm, "every_term"));
    const fs::path dir = fresh_temp_dir("reemit");
    EmitOptions o;
    o.out_dir = dir;
    const EmitResult first = recomp::emit::emit(r.image, fns, o);
    REQUIRE(first.ok);
    REQUIRE(first.tus.size() >= 3);

    // Age every file, then emit again without the synthetic function: only the files whose text
    // changed (the dispatch table, the manifest) get a new mtime; every other TU keeps its old
    // one, so ninja does not rebuild it.
    const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(24);
    for (const fs::path& p : first.tus) fs::last_write_time(p, old_time);
    fs::last_write_time(dir / "gen" / "manifest.json", old_time);
    const std::string synth_tu = recomp::emit::function_symbol(kSynthBase) + ".cpp";
    fns.pop_back();
    const EmitResult second = recomp::emit::emit(r.image, fns, o);
    REQUIRE(second.ok);
    CHECK(second.tus.size() + 1 == first.tus.size());
    for (const fs::path& p : second.tus) {
        const bool changed = p.filename() == "dispatch_table.cpp";
        CHECK_MESSAGE((fs::last_write_time(p) != old_time) == changed, p.string());
    }
    CHECK(fs::last_write_time(dir / "gen" / "manifest.json") != old_time);
    // The same inputs again: nothing is rewritten.
    for (const fs::path& p : second.tus) fs::last_write_time(p, old_time);
    const EmitResult third = recomp::emit::emit(r.image, fns, o);
    REQUIRE(third.ok);
    for (const fs::path& p : third.tus) CHECK(fs::last_write_time(p) == old_time);
    CHECK(read_file(dir / "gen" / "dispatch_table.cpp").find(synth_tu.substr(0, synth_tu.size() - 4)) ==
          std::string::npos);
    fs::remove_all(dir);
}

TEST_CASE("emit: a branch-likely with an untranslated slot stays native when not taken (M1.9)") {
    // gcc's divide-by-zero guard: `beql $a1, $zero, +8; break 7`. Taken (divisor 0) the pair
    // goes to the interpreter at the branch pc; not taken the slot is annulled and translated
    // code simply continues at branch + 8.
    constexpr u32 kBreakWord = 0x000001CDu;  // break 0x7
    const std::vector<u32> words = {
        addiu(kV0, kZero, 1),  // 0x300000
        beql(kA1, kZero, 1),   // 0x300004: beqzl $a1 -> 0x30000c
        kBreakWord,            // 0x300008 likely slot
        addiu(kV0, kV0, 1),    // 0x30000c
        jr(kRa),               // 0x300010
        kNop,                  // 0x300014
    };
    const IrFunction fn = lift_words(kSynthBase, words, "div_guard");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());
    CHECK(hands_over_at(text, 0x00300004u));             // taken: the pair runs in the interpreter
    CHECK_FALSE(plain_return_to(text, 0x00300004u));
    CHECK(text.find("const bool cond = ctx->gpr[5].d[0] == 0ull;") != std::string::npos);
    CHECK(text.find("// not taken: the delay slot is annulled") != std::string::npos);
    CHECK(text.find("goto B_0030000c;") != std::string::npos);  // not taken: native fallthrough
    CHECK(text.find("taken branch-likely, its delay slot is not translated") != std::string::npos);

    // A non-likely branch always runs its slot: the pair still hands over unconditionally.
    const std::vector<u32> plain = {
        beq(kA1, kZero, 1),  // 0x300000
        kBreakWord,          // 0x300004 slot
        jr(kRa),             // 0x300008
        kNop,
    };
    const IrFunction fp = lift_words(kSynthBase, plain, "plain_guard");
    REQUIRE_MESSAGE(fp.liftable, fp.reason);
    const std::string tp = recomp::emit::emit_function_text(fp);
    CHECK(hands_over_at(tp, 0x00300000u));
    CHECK(tp.find("not taken: the delay slot is annulled") == std::string::npos);
}

TEST_CASE("emit: back-edges poll the virtual clock before their goto, forward gotos do not (M2.2)") {
    const std::vector<u32> words = {
        addiu(kA0, kA0, -1),   // 0x300000  loop head
        beq(kA0, kZero, 3),    // 0x300004 -> 0x300014 (forward: no poll)
        kNop,                  // 0x300008
        beq(kZero, kZero, -4), // 0x30000c -> 0x300000 (back-edge)
        kNop,                  // 0x300010 (slot)
        jr(kRa),               // 0x300014
        kNop,                  // 0x300018
    };
    const IrFunction fn = lift_words(kSynthBase, words, "loop");
    REQUIRE_MESSAGE(fn.liftable, fn.reason);
    const std::string text = recomp::emit::emit_function_text(fn);
    REQUIRE(!text.empty());
    // The poll sits right before the backward goto and names the loop head.
    const size_t at = text.find("RECOMP_POLL(ctx, 0x00300000u);\n");
    REQUIRE(at != std::string::npos);
    const size_t next = text.find_first_not_of(' ', text.find('\n', at) + 1);
    CHECK(text.compare(next, 17, "goto B_00300000;\n") == 0);
    CHECK(count_of(text, "RECOMP_POLL(") == 1);
    // ...after the block's cycles were accounted.
    const size_t poll = text.find("RECOMP_POLL(");
    const size_t cyc = text.rfind("RECOMP_BLOCK_CYCLES(", poll);
    CHECK(cyc != std::string::npos);
    CHECK(text.find("goto B_00300000;", cyc) > poll);
}

// Review N3 / S1 (DECISIONS #61, #68): the `pending` argument is the block's cycles up to and
// including the instruction (for BC0x the branch, for a likely-slot store the whole pair), and the
// check after a store tests the event against the block's longest path, not the store's position:
// a write that schedules an event inside the rest of the block must leave at the next instruction.
// The expected numbers come from the decoder's per-op cycle table, so they are exact.
TEST_CASE("emit: pending cycles for a mid-block store, BC0x and a likely slot; the post-store check tests the block span") {
    const auto cyc = [](u32 w) { return u32(recomp::r5900::decode(w).cycles); };
    char buf[160];
    {
        // addiu; sw $v0, 0($a0); addiu; addiu; jr $ra; nop -- one block.
        const std::vector<u32> words = {addiu(kV0, kZero, 1), sw(kV0, kA0, 0), addiu(kV0, kV0, 1),
                                        addiu(kV0, kV0, 1),   jr(kRa),         kNop};
        const IrFunction fn = lift_words(kSynthBase, words, "store_span");
        REQUIRE_MESSAGE(fn.liftable, fn.reason);
        REQUIRE(fn.blocks.size() == 1u);
        const std::string text = recomp::emit::emit_function_text(fn);
        INFO(text);
        u32 span = 0;
        for (u32 w : words) span += cyc(w);
        const u32 at_sw = cyc(words[0]) + cyc(words[1]);
        REQUIRE(at_sw < span);
        std::snprintf(buf, sizeof buf, "RECOMP_BLOCK_GUARD(ctx, %uu, 0x%08xu);", span, kSynthBase);
        CHECK(text.find(buf) != std::string::npos);
        std::snprintf(buf, sizeof buf, "rt::mem_write32(ctx, ea, u32(ctx->gpr[2].d[0]), %uu);", at_sw);
        CHECK(text.find(buf) != std::string::npos);
        std::snprintf(buf, sizeof buf, "if (ctx->exited || ctx->cycles + %uu > ctx->next_event) {", span);
        CHECK(text.find(buf) != std::string::npos);
        // The store's own position is what the block accounts when it leaves there, at pc+4.
        std::snprintf(buf, sizeof buf, "RECOMP_BLOCK_CYCLES(ctx, %uu);", at_sw);
        CHECK(text.find(buf) != std::string::npos);
        std::snprintf(buf, sizeof buf, "RECOMP_RETURN_TO(ctx, 0x%08xu);", kSynthBase + 8u);
        CHECK(text.find(buf) != std::string::npos);
        // The old form (event already due at the store) must be gone.
        std::snprintf(buf, sizeof buf, "ctx->cycles + %uu >= ctx->next_event", at_sw);
        CHECK(text.find(buf) == std::string::npos);
    }
    {
        // addiu; bc0f +1; nop; jr $ra; nop: BC0F reads CPCOND0 at its own cycle.
        const std::vector<u32> words = {addiu(kV0, kZero, 1), kBc0f, kNop, jr(kRa), kNop};
        const IrFunction fn = lift_words(kSynthBase, words, "bc0f_pending");
        REQUIRE_MESSAGE(fn.liftable, fn.reason);
        const std::string text = recomp::emit::emit_function_text(fn);
        INFO(text);
        std::snprintf(buf, sizeof buf, "const bool cond = !ps2::dmac::cpcond0(ctx, %uu);", cyc(words[0]) + cyc(kBc0f));
        CHECK(text.find(buf) != std::string::npos);
    }
    {
        // addiu; beql $a0, $zero, +1; sw $v0, 0($a1) (likely slot); jr $ra; nop.
        const std::vector<u32> words = {addiu(kV0, kZero, 1), beql(kA0, kZero, 1), sw(kV0, kA1, 0), jr(kRa), kNop};
        const IrFunction fn = lift_words(kSynthBase, words, "likely_slot_pending");
        REQUIRE_MESSAGE(fn.liftable, fn.reason);
        const std::string text = recomp::emit::emit_function_text(fn);
        INFO(text);
        const u32 all = cyc(words[0]) + cyc(words[1]) + cyc(words[2]);
        std::snprintf(buf, sizeof buf, "rt::mem_write32(ctx, ea, u32(ctx->gpr[2].d[0]), %uu);", all);
        CHECK(text.find(buf) != std::string::npos);
        std::snprintf(buf, sizeof buf, "if (ctx->exited || ctx->cycles + %uu > ctx->next_event) {", all);
        CHECK(text.find(buf) != std::string::npos);
    }
    // Every generated TU hides the pending-less helpers (recomp/mem.h, tests/unit/gen_tu_test.cpp).
    const std::string any = recomp::emit::emit_function_text(lift_words(kSynthBase, {jr(kRa), kNop}, "tiny"));
    CHECK(any.find("#define RECOMP_GENERATED_TU 1\n#include \"recomp/gen_support.h\"\n") != std::string::npos);
}
