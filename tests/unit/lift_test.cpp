#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "ingest/ingest.h"
#include "lift/ir.h"
#include "lift/r5900/lift.h"
#include "support/asm.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::ir;
using recomp::r5900::ir_to_text;
using recomp::r5900::lift;
using recomp::test::mk_itype;
using recomp::test::mk_jtype;
using recomp::test::mk_rtype;

namespace {

constexpr u32 kNop = 0u;
constexpr u32 kZero = 0, kV0 = 2, kA0 = 4, kA1 = 5, kT9 = 25, kSp = 29, kRa = 31;

constexpr u32 addiu(u32 rt, u32 rs, s32 imm) { return mk_itype(9, rs, rt, imm); }
constexpr u32 beq(u32 rs, u32 rt, s32 off) { return mk_itype(4, rs, rt, off); }
constexpr u32 bne(u32 rs, u32 rt, s32 off) { return mk_itype(5, rs, rt, off); }
constexpr u32 beql(u32 rs, u32 rt, s32 off) { return mk_itype(20, rs, rt, off); }
constexpr u32 j(u32 addr) { return mk_jtype(2, addr >> 2); }
constexpr u32 jal(u32 addr) { return mk_jtype(3, addr >> 2); }
constexpr u32 jr(u32 rs) { return mk_rtype(0, rs, 0, 0, 0, 8); }
constexpr u32 jalr(u32 rd, u32 rs) { return mk_rtype(0, rs, 0, rd, 0, 9); }
constexpr u32 syscall_word() { return mk_rtype(0, 0, 0, 0, 0, 12); }
constexpr u32 teq(u32 rs, u32 rt) { return mk_rtype(0, rs, rt, 0, 0, 0x34); }
constexpr u32 mult1(u32 rd, u32 rs, u32 rt) { return mk_rtype(0x1C, rs, rt, rd, 0, 0x18); }
// vcallms 0x800: starts a VU0 micro program, untranslated until M5 (was vadd.xyzw until COP2
// macro mode landed in M1.7, add.s until COP1 landed in M1.5; those are translated now, see
// vu0_macro_test.cpp). op 0x12 | rs 0x10 | imm15 0x100 in bits 20..6 | funct 0x38 (GNU as).
constexpr u32 kVcallms = 0x4A004038u;
constexpr u32 kDmult = 0x0000001Cu;  // SPECIAL funct 0x1C: absent on the R5900 -> Op::Invalid
constexpr u32 kEret = 0x42000018u;

constexpr u32 kBase = 0x00100000u;

Image make_image(u32 vaddr, const std::vector<u32>& words, u32 flags = 5u /* PF_R | PF_X */) {
    Image img;
    Segment seg;
    seg.vaddr = vaddr;
    seg.flags = flags;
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

IrFunction lift_words(const std::vector<u32>& words, std::vector<u32> blocks = {}, const char* name = "f") {
    const Image img = make_image(kBase, words);
    LiftInput in;
    in.entry = kBase;
    in.end = kBase + u32(words.size()) * 4u;
    in.name = name;
    in.blocks = std::move(blocks);
    return lift(img, in, LiftOptions{});
}

const IrBlock* block_at(const IrFunction& fn, u32 start) {
    for (const IrBlock& b : fn.blocks) {
        if (b.start == start) return &b;
    }
    return nullptr;
}

bool has_term(const IrFunction& fn, Term t) {
    return std::any_of(fn.blocks.begin(), fn.blocks.end(), [t](const IrBlock& b) { return b.term == t; });
}

// addiu; beq -> L; nop; addiu; L: addiu; bne -> L; nop; jal; nop; jr $ra; nop
const std::vector<u32> kStraightBranchLoopCall = {
    addiu(kSp, kSp, -16),      // 0x100000
    beq(kA0, kZero, 2),        // 0x100004 -> 0x100010
    kNop,                      // 0x100008 (slot)
    addiu(kV0, kZero, 1),      // 0x10000c
    addiu(kV0, kV0, 1),        // 0x100010 L:
    bne(kV0, kA1, -2),         // 0x100014 -> 0x100010
    kNop,                      // 0x100018 (slot)
    jal(0x00100040u),          // 0x10001c
    kNop,                      // 0x100020 (slot)
    jr(kRa),                   // 0x100024
    kNop,                      // 0x100028 (slot)
};

void check_straight_branch_loop_call(const IrFunction& fn) {
    REQUIRE(fn.liftable);
    CHECK(fn.reason.empty());
    REQUIRE(fn.blocks.size() == 5);
    CHECK(fn.cycle_estimate == 11);

    const IrBlock& b0 = fn.blocks[0];
    CHECK(b0.start == 0x00100000u);
    CHECK(b0.end == 0x0010000Cu);
    CHECK(b0.term == Term::Branch);
    CHECK(b0.target == 0x00100010u);
    CHECK(b0.fallthrough == 0x0010000Cu);
    CHECK(b0.has_delay_slot);
    REQUIRE(b0.insts.size() == 3);
    CHECK(b0.insts[0].d.op == r5900::Op::ADDIU);
    CHECK(!b0.insts[0].in_delay_slot);
    CHECK(b0.insts[1].d.op == r5900::Op::BEQ);
    CHECK(!b0.insts[1].in_delay_slot);
    CHECK(b0.insts[2].pc == 0x00100008u);
    CHECK(b0.insts[2].in_delay_slot);

    const IrBlock& b1 = fn.blocks[1];
    CHECK(b1.start == 0x0010000Cu);
    CHECK(b1.end == 0x00100010u);
    CHECK(b1.term == Term::Fallthrough);
    CHECK(b1.target == 0);
    CHECK(b1.fallthrough == 0x00100010u);
    CHECK(!b1.has_delay_slot);
    CHECK(b1.insts.size() == 1);

    const IrBlock& b2 = fn.blocks[2];
    CHECK(b2.start == 0x00100010u);
    CHECK(b2.end == 0x0010001Cu);
    CHECK(b2.term == Term::Branch);
    CHECK(b2.target == 0x00100010u);  // the loop back-edge
    CHECK(b2.fallthrough == 0x0010001Cu);
    CHECK(b2.has_delay_slot);

    const IrBlock& b3 = fn.blocks[3];
    CHECK(b3.start == 0x0010001Cu);
    CHECK(b3.end == 0x00100024u);
    CHECK(b3.term == Term::Call);
    CHECK(b3.target == 0x00100040u);
    CHECK(b3.fallthrough == 0x00100024u);
    CHECK(b3.has_delay_slot);

    const IrBlock& b4 = fn.blocks[4];
    CHECK(b4.start == 0x00100024u);
    CHECK(b4.end == 0x0010002Cu);
    CHECK(b4.term == Term::Return);
    CHECK(b4.target == 0);
    CHECK(b4.fallthrough == 0);
    CHECK(b4.has_delay_slot);
    REQUIRE(b4.insts.size() == 2);
    CHECK(b4.insts[1].in_delay_slot);

    // Every instruction of the function is in exactly one block, in order.
    u32 pc = fn.entry;
    for (const IrBlock& b : fn.blocks) {
        CHECK(b.start == pc);
        for (const IrInst& i : b.insts) {
            CHECK(i.pc == pc);
            CHECK(i.word == i.d.word);
            pc += 4;
        }
        CHECK(b.end == pc);
    }
    CHECK(pc == fn.end);
}

}  // namespace

TEST_CASE("lift: straight-line + branch + loop + jal with the inventory's blocks") {
    const IrFunction fn = lift_words(kStraightBranchLoopCall, {0x00100000u, 0x0010000Cu, 0x00100010u, 0x0010001Cu, 0x00100024u});
    check_straight_branch_loop_call(fn);
}

TEST_CASE("lift: the same function with no blocks given recomputes the identical split") {
    const IrFunction a = lift_words(kStraightBranchLoopCall);
    check_straight_branch_loop_call(a);
    // A partial inventory (missing splits after control flow and the loop head) is repaired.
    const IrFunction b = lift_words(kStraightBranchLoopCall, {0x00100000u, 0x0010001Cu});
    check_straight_branch_loop_call(b);
    CHECK(ir_to_text(a) == ir_to_text(b));
}

TEST_CASE("lift: jr $ra / jr $t9 / jalr / syscall terminators") {
    const IrFunction fn = lift_words({
        jr(kRa), kNop,                      // 0x100000: Return
        jr(kT9), kNop,                      // 0x100008: JumpIndirect
        jalr(kRa, kT9), kNop,               // 0x100010: CallIndirect
        syscall_word(),                     // 0x100018: Syscall (no delay slot)
        addiu(kV0, kZero, 3),               // 0x10001c
        teq(kA0, kA1),                      // 0x100020: Trap
        mult1(kV0, kA0, kA1),               // 0x100024: pipeline-1 multiply is plain
        jr(kRa), kNop,                      // 0x100028
    });
    REQUIRE(fn.liftable);
    REQUIRE(fn.blocks.size() == 6);
    CHECK(fn.blocks[0].term == Term::Return);
    CHECK(fn.blocks[0].target == 0);
    CHECK(fn.blocks[0].fallthrough == 0);
    CHECK(fn.blocks[1].term == Term::JumpIndirect);
    CHECK(fn.blocks[1].target == 0);
    CHECK(fn.blocks[1].fallthrough == 0);
    CHECK(fn.blocks[2].term == Term::CallIndirect);
    CHECK(fn.blocks[2].target == 0);
    CHECK(fn.blocks[2].fallthrough == 0x00100018u);
    CHECK(fn.blocks[3].term == Term::Syscall);
    CHECK(fn.blocks[3].start == 0x00100018u);
    CHECK(fn.blocks[3].end == 0x0010001Cu);
    CHECK(fn.blocks[3].fallthrough == 0x0010001Cu);
    CHECK(!fn.blocks[3].has_delay_slot);
    CHECK(fn.blocks[3].insts.size() == 1);
    CHECK(fn.blocks[4].term == Term::Trap);
    CHECK(fn.blocks[4].start == 0x0010001Cu);
    CHECK(fn.blocks[4].end == 0x00100024u);
    CHECK(fn.blocks[4].target == 0x00100024u);
    CHECK(fn.blocks[4].fallthrough == 0x00100024u);
    CHECK(fn.blocks[5].start == 0x00100024u);
    CHECK(fn.blocks[5].term == Term::Return);
    CHECK(fn.blocks[5].insts.size() == 3);
    CHECK(fn.blocks[5].insts[0].d.op == r5900::Op::MULT1);
    CHECK(fn.cycle_estimate == 15);  // 12 instructions, MULT1 costs 4
}

TEST_CASE("lift: branch-likely -> BranchLikely with fallthrough = pc + 8") {
    const IrFunction fn = lift_words({
        beql(kA0, kA1, 1),   // 0x100000 -> 0x100008
        addiu(kV0, kV0, 1),  // 0x100004 (annulled slot)
        jr(kRa), kNop,       // 0x100008
    });
    REQUIRE(fn.liftable);
    REQUIRE(fn.blocks.size() == 2);
    CHECK(fn.blocks[0].term == Term::BranchLikely);
    CHECK(fn.blocks[0].target == 0x00100008u);
    CHECK(fn.blocks[0].fallthrough == 0x00100008u);
    CHECK(fn.blocks[0].has_delay_slot);
    REQUIRE(fn.blocks[0].insts.size() == 2);
    CHECK(fn.blocks[0].insts[1].in_delay_slot);
    CHECK(fn.blocks[0].insts[1].d.op == r5900::Op::ADDIU);
    CHECK(fn.blocks[1].start == 0x00100008u);
}

TEST_CASE("lift: branch in delay slot is not liftable and names the pc") {
    const IrFunction fn = lift_words({
        addiu(kV0, kZero, 1),  // 0x100000
        beq(kA0, kA1, 4),      // 0x100004
        j(0x00100020u),        // 0x100008: control flow in the slot
        kNop,                  // 0x10000c
        jr(kRa), kNop,         // 0x100010
    });
    CHECK(!fn.liftable);
    CHECK(fn.reason.find("branch in delay slot") != std::string::npos);
    CHECK(fn.reason.find("0x00100008") != std::string::npos);
    CHECK(fn.reason.find("0x00100004") != std::string::npos);
    CHECK(fn.blocks.empty());
    CHECK(fn.cycle_estimate == 0);
    const std::string text = ir_to_text(fn);
    CHECK(text.find("liftable=no") != std::string::npos);
    CHECK(text.find("branch in delay slot") != std::string::npos);
}

TEST_CASE("lift: VCALLMS (VU0 micro-program start) ends the block with Unimplemented at its pc") {
    // (Was an MMI op until M1.4, a COP1 op until M1.5 and a COP2 macro op until M1.7; all are
    // plain instructions now, see mmi_test.cpp, cop1_test.cpp and vu0_macro_test.cpp.)
    const IrFunction fn = lift_words({
        addiu(kV0, kZero, 1),   // 0x100000
        kVcallms,               // 0x100004: VU0 micro start -> interpreter from here
        addiu(kV0, kV0, 1),     // 0x100008: not in the same block
        jr(kRa), kNop,          // 0x10000c
    });
    REQUIRE(fn.liftable);
    REQUIRE(fn.blocks.size() == 2);
    const IrBlock& b0 = fn.blocks[0];
    CHECK(b0.term == Term::Unimplemented);
    CHECK(b0.target == 0x00100004u);
    CHECK(b0.fallthrough == 0);
    CHECK(b0.end == 0x00100008u);
    CHECK(!b0.has_delay_slot);
    REQUIRE(b0.insts.size() == 2);
    CHECK(b0.insts[1].d.op == r5900::Op::VCALLMS);
    CHECK(b0.insts[1].d.group == r5900::Group::Cop2Macro);
    const IrBlock& b1 = fn.blocks[1];
    CHECK(b1.start == 0x00100008u);
    CHECK(b1.term == Term::Return);
    CHECK(b1.insts.size() == 3);
    CHECK(fn.cycle_estimate == 5);
}

TEST_CASE("lift: VCALLMS, ERET and an untranslated delay slot hand over to the interpreter") {
    const IrFunction cop2 = lift_words({kVcallms, jr(kRa), kNop});
    REQUIRE(cop2.liftable);
    REQUIRE(cop2.blocks.size() == 2);
    CHECK(cop2.blocks[0].term == Term::Unimplemented);
    CHECK(cop2.blocks[0].target == 0x00100000u);

    const IrFunction eret = lift_words({kEret, jr(kRa), kNop});
    REQUIRE(eret.liftable);
    REQUIRE(eret.blocks.size() == 2);
    CHECK(eret.blocks[0].term == Term::Unimplemented);
    CHECK(!eret.blocks[0].has_delay_slot);
    CHECK(eret.blocks[0].insts.size() == 1);

    // VCALLMS in the slot of a jr: the pair is handed over at the jr's pc, the slot stays paired.
    const IrFunction slot = lift_words({addiu(kV0, kZero, 1), jr(kRa), kVcallms});
    REQUIRE(slot.liftable);
    REQUIRE(slot.blocks.size() == 1);
    CHECK(slot.blocks[0].term == Term::Unimplemented);
    CHECK(slot.blocks[0].target == 0x00100004u);
    CHECK(slot.blocks[0].has_delay_slot);
    REQUIRE(slot.blocks[0].insts.size() == 3);
    CHECK(slot.blocks[0].insts[2].in_delay_slot);
}

TEST_CASE("lift: Op::Invalid ends the block with Term::Invalid at its pc") {
    const IrFunction fn = lift_words({
        addiu(kV0, kZero, 1),  // 0x100000
        kDmult,                // 0x100004: absent on the R5900
        jr(kRa), kNop,         // 0x100008
    });
    REQUIRE(fn.liftable);
    REQUIRE(fn.blocks.size() == 2);
    CHECK(fn.blocks[0].term == Term::Invalid);
    CHECK(fn.blocks[0].target == 0x00100004u);
    CHECK(fn.blocks[0].fallthrough == 0);
    CHECK(fn.blocks[0].insts.size() == 2);
    CHECK(fn.blocks[0].insts[1].d.op == r5900::Op::Invalid);
    CHECK(fn.blocks[1].start == 0x00100008u);
    CHECK(fn.cycle_estimate == 3);  // Invalid costs 0
    CHECK(ir_to_text(fn).find("<invalid>") != std::string::npos);
}

TEST_CASE("lift: bad inputs are not liftable, never abort") {
    const std::vector<u32> words = {addiu(kV0, kZero, 1), jr(kRa), kNop};

    SUBCASE("zero-length function") {
        const Image img = make_image(kBase, words);
        LiftInput in;
        in.entry = kBase;
        in.end = kBase;
        CHECK(!lift(img, in, LiftOptions{}).liftable);
    }
    SUBCASE("outside executable memory") {
        const Image img = make_image(kBase, words, 6u /* PF_R | PF_W, no PF_X */);
        LiftInput in;
        in.entry = kBase;
        in.end = kBase + 12;
        const IrFunction fn = lift(img, in, LiftOptions{});
        CHECK(!fn.liftable);
        CHECK(fn.reason.find("executable") != std::string::npos);
    }
    SUBCASE("range runs past the segment") {
        const Image img = make_image(kBase, words);
        LiftInput in;
        in.entry = kBase;
        in.end = kBase + 16;
        CHECK(!lift(img, in, LiftOptions{}).liftable);
    }
    SUBCASE("block outside the function") {
        const IrFunction fn = lift_words(words, {kBase, kBase + 0x100});
        CHECK(!fn.liftable);
        CHECK(fn.reason.find("0x00100100") != std::string::npos);
    }
    SUBCASE("delay slot beyond the function end") {
        const Image img = make_image(kBase, words);
        LiftInput in;
        in.entry = kBase;
        in.end = kBase + 8;  // cuts between the jr and its slot
        const IrFunction fn = lift(img, in, LiftOptions{});
        CHECK(!fn.liftable);
        CHECK(fn.reason.find("delay slot") != std::string::npos);
    }
}

TEST_CASE("lift: ir_to_text is readable and byte-stable") {
    const IrFunction fn = lift_words(kStraightBranchLoopCall, {}, "demo");
    const std::string a = ir_to_text(fn);
    const std::string b = ir_to_text(fn);
    CHECK(a == b);
    CHECK(a.find("function demo entry=0x00100000 end=0x0010002c blocks=5 cycles=11 liftable=yes\n") == 0);
    CHECK(a.find("block 0x00100000..0x0010000c term=Branch target=0x00100010 fallthrough=0x0010000c delay_slot=yes\n") !=
          std::string::npos);
    CHECK(a.find("  0x00100000: 27bdfff0  addiu $sp, $sp, -16\n") != std::string::npos);
    CHECK(a.find("  0x00100004: 10800002  beq $a0, $zero, 0x00100010\n") != std::string::npos);
    CHECK(a.find("  0x00100008: 00000000  nop  ; delay slot\n") != std::string::npos);
    CHECK(a.find("  0x0010001c: 0c040010  jal 0x00100040\n") != std::string::npos);
    CHECK(a.find("  0x00100024: 03e00008  jr $ra\n") != std::string::npos);
    CHECK(a.find("term=Return target=0x00000000 fallthrough=0x00000000 delay_slot=yes") != std::string::npos);
}

TEST_CASE("lift: hello_sym.elf main lifts with a switch table and function-pointer calls") {
    const IngestResult r = ingest(RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello_sym.elf");
    REQUIRE(r.ok);
    const Image& img = r.image;
    const auto sym = std::find_if(img.symtab.begin(), img.symtab.end(), [](const Symbol& s) { return s.name == "main"; });
    REQUIRE(sym != img.symtab.end());
    CHECK(sym->addr == 0x00100068u);
    CHECK(sym->func);
    REQUIRE(sym->size > 0);

    LiftInput in;
    in.entry = sym->addr;
    in.end = sym->addr + sym->size;
    in.name = sym->name;
    // No blocks: the lift computes the split itself.
    const IrFunction fn = lift(img, in, LiftOptions{});
    REQUIRE(fn.liftable);
    CHECK(fn.reason.empty());
    CHECK(fn.blocks.size() >= 8);
    CHECK(has_term(fn, Term::JumpIndirect));
    CHECK(has_term(fn, Term::CallIndirect));
    CHECK(has_term(fn, Term::Branch));
    CHECK(!has_term(fn, Term::Invalid));
    CHECK(fn.cycle_estimate >= (in.end - in.entry) / 4);

    // Blocks tile [entry, end) exactly, and every static target inside main starts a block.
    u32 pc = fn.entry;
    for (const IrBlock& b : fn.blocks) {
        CHECK(b.start == pc);
        CHECK(b.insts.size() == (b.end - b.start) / 4);
        pc = b.end;
        if (b.target >= fn.entry && b.target < fn.end &&
            (b.term == Term::Branch || b.term == Term::BranchLikely || b.term == Term::Jump)) {
            CHECK(block_at(fn, b.target) != nullptr);
        }
        if (b.fallthrough != 0 && b.fallthrough < fn.end) CHECK(block_at(fn, b.fallthrough) != nullptr);
    }
    CHECK(pc == fn.end);

    const std::string a = ir_to_text(fn);
    const std::string b = ir_to_text(lift(img, in, LiftOptions{}));
    CHECK(a == b);
    CHECK(a.find("function main entry=0x00100068") == 0);
    CHECK(a.find("jalr") != std::string::npos);
    CHECK(a.find("jr $v0") != std::string::npos);

    // The recomputed split equals the split the inventory would hand over.
    std::vector<u32> starts;
    for (const IrBlock& blk : fn.blocks) starts.push_back(blk.start);
    LiftInput with_blocks = in;
    with_blocks.blocks = starts;
    CHECK(ir_to_text(lift(img, with_blocks, LiftOptions{})) == a);
}
