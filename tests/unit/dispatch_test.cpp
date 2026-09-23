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
