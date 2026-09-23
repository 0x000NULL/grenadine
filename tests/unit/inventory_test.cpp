#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "discover/inventory.h"

using namespace recomp;

namespace {

Function fn(u32 entry, u32 end, const char* name, FnSource src, std::vector<u32> blocks) {
    Function f;
    f.entry = entry;
    f.end = end;
    f.name = name;
    f.source = src;
    f.blocks = std::move(blocks);
    return f;
}

Inventory sample() {
    Inventory inv;
    inv.image_sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    // Deliberately out of order and with duplicates: the writer must canonicalize.
    inv.functions.push_back(fn(0x00100068u, 0x001004fcu, "main", FnSource::Symtab, {0x00100068u, 0x001000a0u, 0x00100090u}));
    inv.functions.push_back(fn(0x00100000u, 0x00100054u, "_start", FnSource::Symtab, {0x00100010u, 0x00100000u, 0x00100010u}));
    inv.functions.push_back(fn(0x00100058u, 0x00100060u, "quote\"back\\slash", FnSource::Trace, {}));
    inv.indirect_targets = {0x001003a0u, 0x00100058u, 0x001003a0u};
    VuProgram vu;
    vu.addr = 0x11000000u;
    vu.size = 256;
    vu.sha256 = "deadbeef";
    inv.vu_programs.push_back(vu);
    return inv;
}

const Function* find_fn(const Inventory& inv, u32 entry) {
    auto it = std::find_if(inv.functions.begin(), inv.functions.end(), [&](const Function& f) { return f.entry == entry; });
    return it == inv.functions.end() ? nullptr : &*it;
}

size_t count_lines(const std::string& s) { return static_cast<size_t>(std::count(s.begin(), s.end(), '\n')); }

}  // namespace

TEST_CASE("inventory: JSON round trip is byte-identical and canonical") {
    const Inventory inv = sample();
    const std::string json = inventory_to_json(inv);
    CHECK(json.find("\"version\": 1") != std::string::npos);
    CHECK(json.find("\"entry\": \"0x00100000\"") != std::string::npos);
    CHECK(json.find("quote\\\"back\\\\slash") != std::string::npos);

    Inventory back;
    REQUIRE(inventory_from_json(json, back));
    CHECK(inventory_to_json(back) == json);

    // Canonical order: functions by entry, blocks sorted and unique, targets sorted and unique.
    REQUIRE(back.functions.size() == 3);
    CHECK(back.functions[0].entry == 0x00100000u);
    CHECK(back.functions[0].blocks == std::vector<u32>{0x00100000u, 0x00100010u});
    CHECK(back.functions[1].entry == 0x00100058u);
    CHECK(back.functions[1].blocks == std::vector<u32>{0x00100058u});  // entry always present
    CHECK(back.functions[1].name == "quote\"back\\slash");
    CHECK(back.functions[1].source == FnSource::Trace);
    CHECK(back.functions[2].blocks == std::vector<u32>{0x00100068u, 0x00100090u, 0x001000a0u});
    CHECK(back.indirect_targets == std::vector<u32>{0x00100058u, 0x001003a0u});
    REQUIRE(back.vu_programs.size() == 1);
    CHECK(back.vu_programs[0].size == 256);
    CHECK(back.vu_programs[0].sha256 == "deadbeef");

    // Empty inventory round-trips too.
    const Inventory empty;
    Inventory empty_back;
    REQUIRE(inventory_from_json(inventory_to_json(empty), empty_back));
    CHECK(inventory_to_json(empty_back) == inventory_to_json(empty));
}

TEST_CASE("inventory: from_json tolerates unknown keys and plain integers, rejects garbage") {
    Inventory inv;
    CHECK(inventory_from_json(
        "{\"version\":1,\"extra\":{\"nested\":[1,2,{\"x\":null}]},\"functions\":[{\"entry\":1048576,\"end\":\"0x100010\","
        "\"blocks\":[1048576,\"0x00100008\"],\"future_key\":true}],\"indirect_targets\":[]}",
        inv));
    REQUIRE(inv.functions.size() == 1);
    CHECK(inv.functions[0].entry == 0x00100000u);
    CHECK(inv.functions[0].end == 0x00100010u);
    CHECK(inv.functions[0].blocks == std::vector<u32>{0x00100000u, 0x00100008u});
    CHECK(inv.functions[0].source == FnSource::Static);  // default when absent

    for (const char* bad : {"", "not json", "{", "[1,2]", "{\"functions\": 5}", "{\"functions\":[{\"entry\":\"zz\"}]}",
                            "{\"functions\":[{\"end\":\"0x10\"}]}", "{\"version\":\"1\"}", "{\"version\":0}",
                            "{\"functions\":[{\"entry\":\"0x10\",\"source\":\"magic\"}]}", "{} trailing",
                            "{\"indirect_targets\":[\"0x1\",-1]}", "{\"a\":\"unterminated}"}) {
        Inventory out;
        CHECK_MESSAGE(!inventory_from_json(bad, out), bad);
    }
}

TEST_CASE("inventory: save/load through a file") {
    const auto path = std::filesystem::temp_directory_path() / "recomp_inventory_test.json";
    const Inventory inv = sample();
    REQUIRE(inventory_save(inv, path));
    Inventory back;
    REQUIRE(inventory_load(path, back));
    CHECK(inventory_to_json(back) == inventory_to_json(inv));
    std::filesystem::remove(path);
    CHECK(!inventory_load(path, back));
}

TEST_CASE("inventory: merge is monotone, keeps the higher-priority source, and is idempotent") {
    Inventory prior;
    prior.image_sha256 = "aaa";
    prior.functions.push_back(fn(0x00100000u, 0x00100054u, "_start", FnSource::Symtab, {0x00100000u, 0x00100010u}));
    prior.functions.push_back(fn(0x00100058u, 0x00100060u, "fn_00100058", FnSource::Trace, {0x00100058u}));
    prior.functions.push_back(fn(0x00100200u, 0x00100210u, "only_in_prior", FnSource::Static, {0x00100200u}));
    prior.indirect_targets = {0x00100058u};

    Inventory fresh;
    fresh.image_sha256 = "bbb";
    fresh.functions.push_back(fn(0x00100000u, 0x00100050u, "fn_00100000", FnSource::Static, {0x00100000u, 0x00100028u}));
    fresh.functions.push_back(fn(0x00100058u, 0x00100060u, "add_one", FnSource::Symtab, {0x00100058u}));
    fresh.functions.push_back(fn(0x00100300u, 0x00100310u, "only_in_fresh", FnSource::Static, {0x00100300u}));
    fresh.indirect_targets = {0x00100060u};

    const Inventory m = inventory_merge(prior, fresh);
    CHECK(m.image_sha256 == "bbb");
    REQUIRE(m.functions.size() == 4);

    // Nothing from prior disappears.
    for (const Function& p : prior.functions) {
        const Function* got = find_fn(m, p.entry);
        REQUIRE(got != nullptr);
        for (const u32 b : p.blocks) CHECK(std::binary_search(got->blocks.begin(), got->blocks.end(), b));
        CHECK(got->end >= p.end);
    }
    for (const u32 t : prior.indirect_targets) CHECK(std::binary_search(m.indirect_targets.begin(), m.indirect_targets.end(), t));

    // Symtab (prior) beats Static (fresh): source and name stay, blocks are the union.
    const Function* start = find_fn(m, 0x00100000u);
    REQUIRE(start);
    CHECK(start->source == FnSource::Symtab);
    CHECK(start->name == "_start");
    CHECK(start->end == 0x00100054u);
    CHECK(start->blocks == std::vector<u32>{0x00100000u, 0x00100010u, 0x00100028u});

    // Symtab (fresh) beats Trace (prior): the fresh name and source win.
    const Function* add_one = find_fn(m, 0x00100058u);
    REQUIRE(add_one);
    CHECK(add_one->source == FnSource::Symtab);
    CHECK(add_one->name == "add_one");

    CHECK(find_fn(m, 0x00100300u) != nullptr);
    CHECK(m.indirect_targets == std::vector<u32>{0x00100058u, 0x00100060u});

    // Idempotent.
    CHECK(inventory_to_json(inventory_merge(m, fresh)) == inventory_to_json(m));
    Inventory m_prior = inventory_merge(m, prior);
    CHECK(m_prior.image_sha256 == "aaa");  // the fresh side's hash wins when it is set
    m_prior.image_sha256 = m.image_sha256;
    CHECK(inventory_to_json(m_prior) == inventory_to_json(m));
    CHECK(inventory_to_json(inventory_merge(m, m)) == inventory_to_json(m));
    CHECK(inventory_to_json(inventory_merge(prior, prior)) == inventory_to_json(prior));
}

TEST_CASE("inventory: diff reports exactly the added function and is empty for equal inventories") {
    const Inventory a = sample();
    CHECK(inventory_diff(a, a).empty());

    Inventory b = a;
    b.functions.push_back(fn(0x00100060u, 0x00100068u, "add_two", FnSource::Static, {0x00100060u}));
    const std::string d = inventory_diff(a, b);
    CHECK(count_lines(d) == 1);
    CHECK(d.find("+ function 0x00100060 add_two (static") != std::string::npos);

    // Reverse direction: the same function is reported as removed.
    const std::string r = inventory_diff(b, a);
    CHECK(count_lines(r) == 1);
    CHECK(r.find("- function 0x00100060 add_two") != std::string::npos);

    // Added block inside an existing function, changed source, added indirect target.
    Inventory c = a;
    c.functions[0].blocks.push_back(0x00100100u);
    c.functions[0].source = FnSource::Static;
    c.indirect_targets.push_back(0x00100200u);
    const std::string dc = inventory_diff(a, c);
    CHECK(count_lines(dc) == 3);
    CHECK(dc.find("+ block 0x00100100 in 0x00100068") != std::string::npos);
    CHECK(dc.find("~ function 0x00100068 source symtab -> static") != std::string::npos);
    CHECK(dc.find("+ indirect_target 0x00100200") != std::string::npos);
}
