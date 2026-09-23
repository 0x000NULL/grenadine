#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "discover/discover.h"
#include "discover/inventory.h"
#include "ingest/ingest.h"
#include "recomp/trace.h"
#include "support/asm.h"
#include "support/paths.h"

using namespace recomp;
using recomp::test::mk_itype;
using recomp::test::mk_jtype;
using recomp::test::mk_rtype;

namespace {

std::filesystem::path elf_bin(const char* name) { return RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / name; }

Image load(const char* name) {
    const auto path = elf_bin(name);
    REQUIRE_MESSAGE(std::filesystem::exists(path), path.string());
    const IngestResult r = ingest(path);
    REQUIRE_MESSAGE(r.ok, r.error);
    return r.image;
}

const Function* find_fn(const Inventory& inv, u32 entry) {
    auto it = std::find_if(inv.functions.begin(), inv.functions.end(), [&](const Function& f) { return f.entry == entry; });
    return it == inv.functions.end() ? nullptr : &*it;
}

bool has_block(const Function& f, u32 addr) { return std::binary_search(f.blocks.begin(), f.blocks.end(), addr); }

// --- local R5900 encoders on top of the asm.h packers (register numbers, imm in words for
// branches, byte address for j/jal) ---
constexpr u32 kZero = 0, kAt = 1, kV0 = 2, kA0 = 4, kA2 = 6, kSp = 29, kRa = 31;
constexpr u32 NOP = 0;
constexpr u32 ADDIU(u32 rt, u32 rs, s32 imm) { return mk_itype(9, rs, rt, imm); }
constexpr u32 BEQ(u32 rs, u32 rt, s32 off) { return mk_itype(4, rs, rt, off); }
constexpr u32 BNE(u32 rs, u32 rt, s32 off) { return mk_itype(5, rs, rt, off); }
constexpr u32 BEQL(u32 rs, u32 rt, s32 off) { return mk_itype(20, rs, rt, off); }
constexpr u32 J(u32 addr) { return mk_jtype(2, addr >> 2); }
constexpr u32 JAL(u32 addr) { return mk_jtype(3, addr >> 2); }
constexpr u32 JR(u32 rs) { return mk_rtype(0, rs, 0, 0, 0, 8); }
constexpr u32 JALR(u32 rs) { return mk_rtype(0, rs, 0, kRa, 0, 9); }
constexpr u32 LUI(u32 rt, s32 imm) { return mk_itype(15, 0, rt, imm); }
constexpr u32 SLL(u32 rd, u32 rt, u32 sa) { return mk_rtype(0, 0, rt, rd, sa, 0); }
constexpr u32 ADDU(u32 rd, u32 rs, u32 rt) { return mk_rtype(0, rs, rt, rd, 0, 33); }
constexpr u32 LW(u32 rt, u32 base, s32 off) { return mk_itype(35, base, rt, off); }
constexpr u32 INVALID = 0x4C000000u;  // COP3: absent on the EE, decodes as Op::Invalid

// One R+X segment at `vaddr` holding `words`; entry = vaddr.
Image synth(u32 vaddr, const std::vector<u32>& words) {
    Image img;
    img.title = "synth";
    img.entry = vaddr;
    img.source_sha256 = "synthetic";
    Segment s;
    s.vaddr = vaddr;
    s.flags = 0x4u | 0x1u;  // PF_R | PF_X
    for (const u32 w : words) {
        s.bytes.push_back(static_cast<u8>(w & 0xFFu));
        s.bytes.push_back(static_cast<u8>((w >> 8) & 0xFFu));
        s.bytes.push_back(static_cast<u8>((w >> 16) & 0xFFu));
        s.bytes.push_back(static_cast<u8>((w >> 24) & 0xFFu));
    }
    s.filesz = static_cast<u32>(s.bytes.size());
    s.memsz = s.filesz;
    img.segments.push_back(std::move(s));
    return img;
}

// The seven `switch` cases of hello's classify(), in the order they sit in .rodata at 0x100528.
const std::vector<u32> kHelloSwitchTargets = {0x001003a0u, 0x00100418u, 0x00100458u, 0x00100474u,
                                              0x00100488u, 0x001004acu, 0x001004c0u};

}  // namespace

TEST_CASE("discover hello_sym.elf: symtab names the four functions, blocks and ends match objdump") {
    const Image img = load("hello_sym.elf");
    const Inventory inv = discover(img, nullptr, nullptr);
    CHECK(inv.image_sha256 == img.source_sha256);
    REQUIRE(inv.functions.size() == 4);

    const Function* start = find_fn(inv, 0x00100000u);
    REQUIRE(start);
    CHECK(start->name == "_start");
    CHECK(start->source == FnSource::Symtab);
    CHECK(start->end == 0x00100054u);
    CHECK(start->blocks == std::vector<u32>{0x00100000u, 0x00100010u, 0x0010001cu, 0x00100028u, 0x00100040u, 0x0010004cu});

    const Function* add_one = find_fn(inv, 0x00100058u);
    REQUIRE(add_one);
    CHECK(add_one->name == "add_one");
    CHECK(add_one->source == FnSource::Symtab);
    CHECK(add_one->end == 0x00100060u);
    CHECK(add_one->blocks == std::vector<u32>{0x00100058u});

    const Function* add_two = find_fn(inv, 0x00100060u);
    REQUIRE(add_two);
    CHECK(add_two->name == "add_two");
    CHECK(add_two->source == FnSource::Symtab);
    CHECK(add_two->end == 0x00100068u);

    const Function* main_fn = find_fn(inv, 0x00100068u);
    REQUIRE(main_fn);
    CHECK(main_fn->name == "main");
    CHECK(main_fn->source == FnSource::Symtab);
    CHECK(main_fn->end == 0x001004fcu);  // symtab size 1172 = 0x494
    CHECK(main_fn->blocks.size() >= 8);
    CHECK(has_block(*main_fn, 0x001000a0u));  // bne loop head
    CHECK(has_block(*main_fn, 0x001002e8u));  // after the first jalr
    CHECK(has_block(*main_fn, 0x00100304u));  // after the second jalr
    CHECK(has_block(*main_fn, 0x001004f0u));  // beq target
    CHECK(has_block(*main_fn, 0x0010038cu));  // beqz fall-through before the jump table
    // Jump-table heuristic: the `jr v0` at 0x100398 reads its table at 0x100528.
    for (const u32 t : kHelloSwitchTargets) CHECK_MESSAGE(has_block(*main_fn, t), t);
    CHECK(inv.indirect_targets == kHelloSwitchTargets);
    CHECK(inv.vu_programs.empty());

    CHECK(discover_summary(inv) == "functions=4 (symtab=4 static=0 trace=0) blocks=" + std::to_string(
                                       start->blocks.size() + add_one->blocks.size() + add_two->blocks.size() +
                                       main_fn->blocks.size()) +
                                       " indirect_targets=7 vu_programs=0");
}

TEST_CASE("discover hello.elf (stripped): static analysis equals the symtab result, function-pointer targets need the trace") {
    const Image sym = load("hello_sym.elf");
    const Image img = load("hello.elf");
    const Inventory by_symtab = discover(sym, nullptr, nullptr);
    const Inventory by_static = discover(img, nullptr, nullptr);

    // Reachable from the entry: _start and main. Named by convention, source Static.
    REQUIRE(by_static.functions.size() == 2);
    const Function* start = find_fn(by_static, 0x00100000u);
    const Function* main_fn = find_fn(by_static, 0x00100068u);
    REQUIRE(start);
    REQUIRE(main_fn);
    CHECK(start->name == "fn_00100000");
    CHECK(start->source == FnSource::Static);
    CHECK(main_fn->name == "fn_00100068");
    CHECK(main_fn->source == FnSource::Static);
    // add_one / add_two are only reachable through the fns[] pointer table: not statically.
    CHECK(find_fn(by_static, 0x00100058u) == nullptr);
    CHECK(find_fn(by_static, 0x00100060u) == nullptr);

    // "hello_sym by symtab == hello static": same blocks and ends for the functions both find.
    for (const Function& f : by_static.functions) {
        const Function* s = find_fn(by_symtab, f.entry);
        REQUIRE(s);
        CHECK(s->blocks == f.blocks);
        CHECK(s->end == f.end);
    }
    CHECK(by_static.indirect_targets == by_symtab.indirect_targets);

    // A profile round reports the two pointer-called functions (and a pc inside main that is
    // not a block start yet): they become Trace functions / a new block of main.
    rt::Trace trace;
    trace_record_interp_entry(&trace, 0x00100060u);
    trace_record_interp_entry(&trace, 0x00100058u);
    trace_record_indirect_miss(&trace, 0x0010006cu);
    const Inventory with_trace = discover(img, &by_static, &trace);
    REQUIRE(with_trace.functions.size() == 4);
    const Function* add_one = find_fn(with_trace, 0x00100058u);
    const Function* add_two = find_fn(with_trace, 0x00100060u);
    REQUIRE(add_one);
    REQUIRE(add_two);
    CHECK(add_one->source == FnSource::Trace);
    CHECK(add_one->name == "fn_00100058");
    CHECK(add_one->end == 0x00100060u);
    CHECK(add_one->blocks == std::vector<u32>{0x00100058u});
    CHECK(add_two->source == FnSource::Trace);
    CHECK(add_two->end == 0x00100068u);
    const Function* main2 = find_fn(with_trace, 0x00100068u);
    REQUIRE(main2);
    CHECK(main2->source == FnSource::Static);
    CHECK(has_block(*main2, 0x0010006cu));
    CHECK(main2->blocks.size() == main_fn->blocks.size() + 1);
    CHECK(std::binary_search(with_trace.indirect_targets.begin(), with_trace.indirect_targets.end(), 0x0010006cu));

    // Monotone: the prior static result is contained in the traced one.
    const std::string d = inventory_diff(by_static, with_trace);
    CHECK(d.find("- ") == std::string::npos);
    CHECK(d.find("+ function 0x00100058") != std::string::npos);
    CHECK(d.find("+ function 0x00100060") != std::string::npos);

    // A second round with the same trace adds nothing (fixed point).
    const Inventory again = discover(img, &with_trace, &trace);
    CHECK(inventory_to_json(again) == inventory_to_json(with_trace));
    CHECK(inventory_diff(with_trace, again).empty());
}

TEST_CASE("discover: forward branch, backward loop, JAL, branch-likely and Op::Invalid on synthetic code") {
    const u32 base = 0x00100000u;
    const std::vector<u32> words = {
        /* 0x100000 */ ADDIU(kSp, kSp, -16),
        /* 0x100004 */ BEQ(kV0, kZero, 3),    // conditional -> 0x100014, falls through to 0x10000c
        /* 0x100008 */ NOP,
        /* 0x10000c */ ADDIU(kV0, kV0, 1),
        /* 0x100010 */ NOP,
        /* 0x100014 */ ADDIU(kV0, kV0, 2),    // loop head
        /* 0x100018 */ BNE(kV0, kZero, -2),   // -> 0x100014
        /* 0x10001c */ NOP,
        /* 0x100020 */ JAL(base + 0x40),
        /* 0x100024 */ NOP,
        /* 0x100028 */ JAL(base + 0x60),
        /* 0x10002c */ NOP,
        /* 0x100030 */ JR(kRa),
        /* 0x100034 */ NOP,
        /* 0x100038 */ NOP,                   // padding: never part of a function
        /* 0x10003c */ NOP,
        /* 0x100040 */ BEQL(kV0, kZero, 2),   // -> 0x10004c
        /* 0x100044 */ NOP,
        /* 0x100048 */ ADDIU(kV0, kV0, 3),
        /* 0x10004c */ JR(kRa),
        /* 0x100050 */ NOP,
        /* 0x100054 */ NOP,
        /* 0x100058 */ NOP,
        /* 0x10005c */ NOP,
        /* 0x100060 */ ADDIU(kV0, kV0, 4),
        /* 0x100064 */ INVALID,               // ends block and function
        /* 0x100068 */ JR(kRa),               // unreachable
        /* 0x10006c */ NOP,
    };
    const Image img = synth(base, words);
    const Inventory inv = discover(img, nullptr, nullptr);
    REQUIRE(inv.functions.size() == 3);

    const Function& a = inv.functions[0];
    CHECK(a.entry == base);
    CHECK(a.name == "fn_00100000");
    CHECK(a.source == FnSource::Static);
    CHECK(a.end == base + 0x38);
    CHECK(a.blocks == std::vector<u32>{base, base + 0x0c, base + 0x14, base + 0x20, base + 0x28, base + 0x30});

    const Function& b = inv.functions[1];
    CHECK(b.entry == base + 0x40);
    CHECK(b.name == "fn_00100040");
    CHECK(b.end == base + 0x54);
    CHECK(b.blocks == std::vector<u32>{base + 0x40, base + 0x48, base + 0x4c});

    const Function& c = inv.functions[2];
    CHECK(c.entry == base + 0x60);
    CHECK(c.end == base + 0x68);
    CHECK(c.blocks == std::vector<u32>{base + 0x60});
    CHECK(inv.indirect_targets.empty());
}

TEST_CASE("discover: an unconditional `b` (beq $0,$0) has no fall-through successor") {
    const u32 base = 0x00100000u;
    const std::vector<u32> words = {
        /* 0x100000 */ BEQ(kZero, kZero, 2),  // b 0x10000c
        /* 0x100004 */ NOP,
        /* 0x100008 */ INVALID,               // would become a block if the fall-through were followed
        /* 0x10000c */ JR(kRa),
        /* 0x100010 */ NOP,
    };
    const Inventory inv = discover(synth(base, words), nullptr, nullptr);
    REQUIRE(inv.functions.size() == 1);
    CHECK(inv.functions[0].blocks == std::vector<u32>{base, base + 0x0c});
    CHECK(inv.functions[0].end == base + 0x14);
}

TEST_CASE("discover: jump table through lui/addiu base + sll 2 index + lw resolves block starts") {
    const u32 base = 0x00100000u;
    std::vector<u32> words = {
        /* 0x100000 */ LUI(kA2, 0x0010),
        /* 0x100004 */ ADDIU(kA2, kA2, 0x0100),  // table at 0x100100
        /* 0x100008 */ SLL(kV0, kA0, 2),
        /* 0x10000c */ ADDU(kV0, kA2, kV0),
        /* 0x100010 */ LW(kV0, kV0, 0),
        /* 0x100014 */ JR(kV0),
        /* 0x100018 */ NOP,
        /* 0x10001c */ JR(kRa),               // case 0
        /* 0x100020 */ NOP,
        /* 0x100024 */ ADDIU(kV0, kV0, 1),    // case 1
        /* 0x100028 */ JR(kRa),
        /* 0x10002c */ NOP,
    };
    while (words.size() < 0x100 / 4) words.push_back(NOP);
    words.push_back(base + 0x1c);
    words.push_back(base + 0x24);
    words.push_back(0);  // not code: ends the table
    words.push_back(base + 0x1c);  // beyond the terminator: must not be read
    const Image img = synth(base, words);
    const Inventory inv = discover(img, nullptr, nullptr);
    REQUIRE(inv.functions.size() == 1);
    const Function& f = inv.functions[0];
    CHECK(f.blocks == std::vector<u32>{base, base + 0x1c, base + 0x24});
    CHECK(f.end == base + 0x30);
    CHECK(inv.indirect_targets == std::vector<u32>{base + 0x1c, base + 0x24});
}

TEST_CASE("discover: jalr falls through, prologue heuristic finds an unreferenced function, prior seeds are kept") {
    const u32 base = 0x00100000u;
    const std::vector<u32> words = {
        /* 0x100000 */ JALR(kV0),
        /* 0x100004 */ NOP,
        /* 0x100008 */ JR(kRa),
        /* 0x10000c */ NOP,
        /* 0x100010 */ ADDIU(kSp, kSp, -32),  // prologue: unreferenced function
        /* 0x100014 */ JR(kRa),
        /* 0x100018 */ ADDIU(kSp, kSp, 32),
        /* 0x10001c */ ADDIU(kAt, kAt, -8),   // not a prologue (wrong register)
        /* 0x100020 */ ADDIU(kSp, kSp, -4),   // not a prologue (not a multiple of 8)
        /* 0x100024 */ NOP,
    };
    const Image img = synth(base, words);
    const Inventory inv = discover(img, nullptr, nullptr);
    REQUIRE(inv.functions.size() == 2);
    CHECK(inv.functions[0].blocks == std::vector<u32>{base, base + 0x08});
    CHECK(inv.functions[0].end == base + 0x10);
    CHECK(inv.functions[1].entry == base + 0x10);
    CHECK(inv.functions[1].source == FnSource::Static);
    CHECK(inv.functions[1].end == base + 0x1c);
    CHECK(inv.indirect_targets.empty());

    // A prior inventory's function outside the image survives the merge; its blocks are kept.
    Inventory prior;
    Function ghost;
    ghost.entry = 0x00200000u;
    ghost.end = 0x00200008u;
    ghost.name = "ghost";
    ghost.source = FnSource::Trace;
    ghost.blocks = {0x00200000u};
    prior.functions.push_back(ghost);
    const Inventory merged = discover(img, &prior, nullptr);
    REQUIRE(merged.functions.size() == 3);
    CHECK(find_fn(merged, 0x00200000u) != nullptr);
    CHECK(find_fn(merged, 0x00200000u)->name == "ghost");
}

TEST_CASE("discover: deterministic - two runs give identical JSON") {
    const Image img = load("hello_sym.elf");
    const std::string a = inventory_to_json(discover(img, nullptr, nullptr));
    const std::string b = inventory_to_json(discover(img, nullptr, nullptr));
    CHECK(a == b);
    CHECK(!a.empty());
    const Image stripped = load("hello.elf");
    CHECK(inventory_to_json(discover(stripped, nullptr, nullptr)) == inventory_to_json(discover(stripped, nullptr, nullptr)));
}

TEST_CASE("trace_load_json reads what trace_write_json wrote and ignores the rest") {
    const auto path = std::filesystem::temp_directory_path() / "recomp_discover_trace_test.json";
    rt::Trace t;
    t.cycles_total = 12345;
    t.cycles_translated = 100;
    trace_record_interp_entry(&t, 0x00100060u);
    trace_record_interp_entry(&t, 0x00100058u);
    trace_record_indirect_miss(&t, 0x001003a0u);
    REQUIRE(trace_write_json(t, path.string().c_str()));
    rt::Trace back;
    REQUIRE(rt::trace_load_json(path, back));
    CHECK(back.interp_entries == std::vector<u32>{0x00100058u, 0x00100060u});
    CHECK(back.indirect_misses == std::vector<u32>{0x001003a0u});
    std::filesystem::remove(path);
    CHECK(!rt::trace_load_json(path, back));

    // Tolerant: whitespace, missing keys, unknown keys; strict about the array shape.
    auto write = [&](const char* text) {
        std::FILE* f = std::fopen(path.string().c_str(), "wb");
        REQUIRE(f);
        std::fputs(text, f);
        std::fclose(f);
    };
    write("{ \"future\": {\"x\": [1]}, \"indirect_misses\" : [ 3 , 1 , 3 ] }\n");
    REQUIRE(rt::trace_load_json(path, back));
    CHECK(back.interp_entries.empty());
    CHECK(back.indirect_misses == std::vector<u32>{1, 3});
    write("[1,2]");
    CHECK(!rt::trace_load_json(path, back));
    write("{\"interp_entries\":[1,}");
    CHECK(!rt::trace_load_json(path, back));
    std::filesystem::remove(path);
}
