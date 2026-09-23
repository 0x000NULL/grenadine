#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <cstdio>
#include <string>

#include "ps2/mmio.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/mem.h"
#include "recomp/trace.h"

using namespace recomp;
using namespace recomp::rt;

namespace {
int g_calls_a = 0;
int g_calls_b = 0;

// Translated stubs: A "executes" a block and falls through to B; B exits the guest.
void fn_a(Ctx* ctx) {
    ++g_calls_a;
    ctx->cycles += 10;
    if (ctx->trace) ctx->trace->cycles_translated += 10;
    ctx->pc = 0x00100040;
}
void fn_b(Ctx* ctx) {
    ++g_calls_b;
    ctx->cycles += 5;
    if (ctx->trace) ctx->trace->cycles_translated += 5;
    ctx->exit_code = 9;
    ctx->exited = true;
}

constexpr Entry kEntries[] = {
    {0x00100000, fn_a},
    {0x00100040, fn_b},
};
constexpr EntryTable kTable{kEntries, 2};

struct Fixture {
    Ctx* ctx = ctx_create();
    Fixture() {
        g_calls_a = g_calls_b = 0;
        ps2::mmio_set_sio_sink([](const char*, std::size_t) {});
    }
    ~Fixture() {
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

std::string read_file(const char* path) {
    std::string out;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return out;
    char buf[256];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}
}  // namespace

TEST_CASE("dispatch: lookup hits every entry and misses everything else") {
    CHECK(lookup(kTable, 0x00100000) == fn_a);
    CHECK(lookup(kTable, 0x00100040) == fn_b);
    CHECK(lookup(kTable, 0x00100004) == nullptr);
    CHECK(lookup(kTable, 0x000FFFFC) == nullptr);
    CHECK(lookup(kTable, 0x00100044) == nullptr);
    CHECK(lookup(kTable, 0) == nullptr);
    CHECK(lookup(kTable, 0xFFFFFFFF) == nullptr);

    const EntryTable empty{nullptr, 0};
    CHECK(lookup(empty, 0x00100000) == nullptr);

    const Entry one[] = {{0x00200000, fn_b}};
    const EntryTable single{one, 1};
    CHECK(lookup(single, 0x00200000) == fn_b);
    CHECK(lookup(single, 0x001FFFFF) == nullptr);
    CHECK(lookup(single, 0x00200001) == nullptr);
}

TEST_CASE("dispatch: run with translate=true chains translated functions until exit") {
    Fixture f;
    Trace trace;
    f.ctx->trace = &trace;
    f.ctx->pc = 0x00100000;
    const int rc = run(f.ctx, kTable, true);
    CHECK(rc == 9);
    CHECK(f.ctx->exited);
    CHECK(g_calls_a == 1);
    CHECK(g_calls_b == 1);
    CHECK(f.ctx->cycles == 15);
    CHECK(trace.cycles_total == 15);
    CHECK(trace.cycles_translated == 15);
    CHECK(trace.interp_entries.empty());
    CHECK(trace.indirect_misses.empty());
}

TEST_CASE("dispatch: run with translate=true records a miss and falls back to the interpreter") {
    Fixture f;
    Trace trace;
    f.ctx->trace = &trace;
    f.ctx->pc = 0x00100008;  // not in the table
    // A `break` at the miss address stops the interpreter there (exit code 251, see ps2/interp.h)
    // before it can fall through the zeroed RAM (NOPs) into fn_b's entry.
    mem_write32(f.ctx, 0x00100008, 0x0000000Du);
    const int rc = run(f.ctx, kTable, true);
    CHECK(rc == 251);
    CHECK(f.ctx->exited);
    CHECK(g_calls_a == 0);
    CHECK(g_calls_b == 0);
    REQUIRE(trace.indirect_misses.size() == 1);
    CHECK(trace.indirect_misses[0] == 0x00100008);
    REQUIRE(trace.interp_entries.size() == 1);
    CHECK(trace.interp_entries[0] == 0x00100008);
}

TEST_CASE("dispatch: run with translate=false never calls translated code") {
    Fixture f;
    Trace trace;
    f.ctx->trace = &trace;
    f.ctx->pc = 0x00100000;  // IS in the table, must be ignored
    mem_write32(f.ctx, 0x00100000, 0x0000000Du);  // `break`: interpreter exit 251, not fn_a's 9
    const int rc = run(f.ctx, kTable, false);
    CHECK(rc == 251);
    CHECK(g_calls_a == 0);
    CHECK(g_calls_b == 0);
    CHECK(trace.indirect_misses.empty());
    REQUIRE(trace.interp_entries.size() == 1);
    CHECK(trace.interp_entries[0] == 0x00100000);
}

namespace {
// M1.13 livelock shape: fn_self hands the instruction at its own entry (which is a table entry)
// over to the interpreter, exactly as translated ee/muldiv did at 0x11d5ec (a beqzl with a
// `break` in its likely slot at a block start). Before the fix the dispatcher looked the pc up
// again and re-entered fn_self forever; the guard below turns a regression into a failure
// instead of a hang.
constexpr u32 kSelf = 0x00100100u;
int g_calls_self = 0;
void fn_self(Ctx* ctx) {
    if (++g_calls_self > 3) {  // regression guard: re-entered after its own hand-over
        ctx->exit_code = 99;
        ctx->exited = true;
        return;
    }
    ctx->cycles += 2;
    if (ctx->trace) ctx->trace->cycles_translated += 2;
    ctx->handover = 1u;     // RECOMP_REQUEST_INTERP(ctx);
    ctx->pc = kSelf;        // RECOMP_RETURN_TO(ctx, kSelf)
}
void fn_after(Ctx* ctx) {  // the next table entry: reached through the interpreter
    ++g_calls_b;
    ctx->exit_code = 7;
    ctx->exited = true;
}
constexpr Entry kSelfEntries[] = {
    {kSelf, fn_self},
    {kSelf + 8, fn_after},
};
constexpr EntryTable kSelfTable{kSelfEntries, 2};
}  // namespace

TEST_CASE("dispatch: a hand-over at a pc that is also a table entry interprets it instead of re-entering (M1.13)") {
    Fixture f;
    g_calls_self = 0;
    Trace trace;
    f.ctx->trace = &trace;
    f.ctx->pc = kSelf;
    mem_write32(f.ctx, kSelf, 0x24020005u);      // addiu $v0, $zero, 5
    mem_write32(f.ctx, kSelf + 4, 0x24030006u);  // addiu $v1, $zero, 6
    const int rc = run(f.ctx, kSelfTable, true);
    CHECK(rc == 7);
    CHECK(g_calls_self == 1);  // entered once; the hand-over did not bounce back into it
    CHECK(g_calls_b == 1);
    CHECK(f.ctx->gpr[2].d[0] == 5);  // the interpreter ran the handed-over instruction...
    CHECK(f.ctx->gpr[3].d[0] == 6);  // ...and the next one, up to the next table entry
    CHECK(f.ctx->handover == 0u);    // consumed by the dispatcher
    CHECK(f.ctx->cycles == 2 + 2);   // fn_self's 2 + two interpreted instructions
    CHECK(trace.cycles_translated == 2);
    // A hand-over is an interpreter entry, not an indirect miss.
    REQUIRE(trace.interp_entries.size() == 1);
    CHECK(trace.interp_entries[0] == kSelf);
    CHECK(trace.indirect_misses.empty());
}

TEST_CASE("dispatch: a hand-over whose first instruction stops the guest ends the run there") {
    Fixture f;
    g_calls_self = 0;
    f.ctx->pc = kSelf;
    mem_write32(f.ctx, kSelf, 0x0000000Du);  // break: exit 251 (ps2/interp.h)
    CHECK(run(f.ctx, kSelfTable, true) == 251);
    CHECK(g_calls_self == 1);
    CHECK(g_calls_b == 0);
    CHECK(f.ctx->pc == kSelf + 4);
}

TEST_CASE("dispatch: gen_bad_entry (the entry switch's default) reports and stops with kExitBadEntry") {
    Fixture f;
    f.ctx->pc = 0x00100004;
    gen_bad_entry(f.ctx, 0x00100000);
    CHECK(f.ctx->exited);
    CHECK(f.ctx->exit_code == kExitBadEntry);
    CHECK(kExitBadEntry == 246);
    CHECK(f.ctx->pc == 0x00100004);  // left where it was, for the report

    // Through the dispatch loop: a translated function whose switch falls to default.
    Fixture g;
    const Entry bad[] = {{0x00100000, [](Ctx* ctx) { gen_bad_entry(ctx, 0x000FFFF0); }}};
    g.ctx->pc = 0x00100000;
    CHECK(run(g.ctx, EntryTable{bad, 1}, true) == kExitBadEntry);
}

TEST_CASE("dispatch: run without a trace works and returns immediately if already exited") {
    Fixture f;
    f.ctx->pc = 0x00100000;
    f.ctx->exited = true;
    f.ctx->exit_code = 3;
    CHECK(run(f.ctx, kTable, true) == 3);
    CHECK(g_calls_a == 0);
}

TEST_CASE("dispatch: trace dedupes and writes deterministic sorted JSON") {
    Trace t;
    trace_record_interp_entry(&t, 0x00100200);
    trace_record_interp_entry(&t, 0x00100000);
    trace_record_interp_entry(&t, 0x00100200);
    trace_record_interp_entry(&t, 0x00100100);
    trace_record_indirect_miss(&t, 0xFFFFFFF0);
    trace_record_indirect_miss(&t, 0x00000010);
    trace_record_indirect_miss(&t, 0xFFFFFFF0);
    REQUIRE(t.interp_entries.size() == 3);
    CHECK(t.interp_entries[0] == 0x00100000);
    CHECK(t.interp_entries[1] == 0x00100100);
    CHECK(t.interp_entries[2] == 0x00100200);
    REQUIRE(t.indirect_misses.size() == 2);
    CHECK(t.indirect_misses[0] == 0x00000010);
    CHECK(t.indirect_misses[1] == 0xFFFFFFF0);
    t.cycles_total = 123456789012ull;
    t.cycles_translated = 42;

    const char* path = "recomp_dispatch_test_trace.json";
    REQUIRE(trace_write_json(t, path));
    const std::string got = read_file(path);
    std::remove(path);
    CHECK(got ==
          "{\"cycles_total\":123456789012,\"cycles_translated\":42,"
          "\"interp_entries\":[1048576,1048832,1049088],"
          "\"indirect_misses\":[16,4294967280],"
          "\"vu_uploads\":[],\"dyn_code\":[]}\n");

    Trace empty;
    REQUIRE(trace_write_json(empty, path));
    const std::string got_empty = read_file(path);
    std::remove(path);
    CHECK(got_empty ==
          "{\"cycles_total\":0,\"cycles_translated\":0,\"interp_entries\":[],"
          "\"indirect_misses\":[],\"vu_uploads\":[],\"dyn_code\":[]}\n");

    CHECK_FALSE(trace_write_json(empty, "/nonexistent-dir-recomp/trace.json"));
}

TEST_CASE("dispatch: interpreted cycles are attributed per unit pc while translating (M1.9)") {
    Fixture f;
    g_calls_self = 0;
    Trace trace;
    f.ctx->trace = &trace;
    f.ctx->pc = kSelf;
    mem_write32(f.ctx, kSelf, 0x24020005u);      // addiu $v0, $zero, 5
    mem_write32(f.ctx, kSelf + 4, 0x24030006u);  // addiu $v1, $zero, 6
    CHECK(run(f.ctx, kSelfTable, true) == 7);
    // Both handed-over instructions, one entry each; together they are exactly the cycles that
    // are not translated.
    REQUIRE(trace.interp_cycles.size() == 2);
    CHECK(trace.interp_cycles.count(kSelf) == 1);
    CHECK(trace.interp_cycles.count(kSelf + 4) == 1);
    u64 sum = 0;
    for (const auto& [pc, n] : trace.interp_cycles) sum += n;
    CHECK(sum == trace.cycles_total - trace.cycles_translated);
    CHECK(sum == 2);

    // A miss (not a hand-over) is attributed the same way.
    Fixture g;
    Trace t2;
    g.ctx->trace = &t2;
    g.ctx->pc = 0x00100008;
    mem_write32(g.ctx, 0x00100008, 0x24020001u);  // addiu $v0, $zero, 1
    mem_write32(g.ctx, 0x0010000C, 0x0000000Du);  // break: exit 251
    CHECK(run(g.ctx, kTable, true) == 251);
    REQUIRE(t2.interp_cycles.size() == 2);
    CHECK(t2.interp_cycles.begin()->first == 0x00100008);

    // Interpreter-only runs record no histogram (every cycle is interpreted by definition).
    Fixture h;
    Trace t3;
    h.ctx->trace = &t3;
    h.ctx->pc = 0x00100000;
    mem_write32(h.ctx, 0x00100000, 0x0000000Du);
    CHECK(run(h.ctx, kTable, false) == 251);
    CHECK(t3.interp_cycles.empty());
}

TEST_CASE("dispatch: trace JSON carries interp_cycles only when recorded") {
    Trace t;
    t.cycles_total = 10;
    t.cycles_translated = 4;
    trace_record_interp_entry(&t, 0x00100000);
    trace_record_interp_cycles(&t, 0x00100004, 2);
    trace_record_interp_cycles(&t, 0x00100000, 3);
    trace_record_interp_cycles(&t, 0x00100000, 1);
    const char* path = "recomp_dispatch_test_trace_hist.json";
    REQUIRE(trace_write_json(t, path));
    const std::string got = read_file(path);
    std::remove(path);
    CHECK(got ==
          "{\"cycles_total\":10,\"cycles_translated\":4,\"interp_entries\":[1048576],"
          "\"indirect_misses\":[],\"interp_cycles\":[[1048576,4],[1048580,2]],"
          "\"vu_uploads\":[],\"dyn_code\":[]}\n");
}
