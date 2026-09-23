// Stage 5 (link) unit tests: target table, the generated game CMakeLists.txt and the recomp root
// locator. Running cmake/ninja is the e2e test's job (tests/e2e/hello.cmake), not this file's.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "emit/emit.h"
#include "link/link.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::link;

namespace {

size_t count_of(const std::string& hay, const std::string& needle) {
    size_t n = 0;
    for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + needle.size())) ++n;
    return n;
}

}  // namespace

TEST_CASE("link: target_from_triple knows both M0 triples and rejects the rest") {
    const std::filesystem::path root = "/work";
    Target t;
    REQUIRE(target_from_triple("x86_64-linux", root, t));
    CHECK(t.triple == "x86_64-linux");
    CHECK(t.exe_suffix == "");
    CHECK(t.toolchain_file == root / "cmake" / "toolchain-x86_64-linux.cmake");

    REQUIRE(target_from_triple("x86_64-windows", root, t));
    CHECK(t.triple == "x86_64-windows");
    CHECK(t.exe_suffix == ".exe");
    CHECK(t.toolchain_file == root / "cmake" / "toolchain-x86_64-windows.cmake");

    Target untouched;
    untouched.triple = "keep";
    CHECK_FALSE(target_from_triple("aarch64-macos", root, untouched));
    CHECK_FALSE(target_from_triple("", root, untouched));
    CHECK_FALSE(target_from_triple("x86_64-linux-gnu", root, untouched));
    CHECK(untouched.triple == "keep");

    // Every advertised triple resolves and its toolchain file exists in the checkout.
    for (const std::string& triple : known_triples()) {
        Target k;
        REQUIRE(target_from_triple(triple, RECOMP_SOURCE_DIR, k));
        CHECK(std::filesystem::is_regular_file(k.toolchain_file));
    }
}

TEST_CASE("link: generated CMakeLists is deterministic and lists every TU once") {
    const std::vector<std::string> tus_a = {"gen/fn_00100068.cpp", "gen/fn_00100000.cpp", "gen/fn_00100068.cpp",
                                            "gen\\fn_001000f0.cpp"};
    const std::vector<std::string> tus_b = {"gen/fn_001000f0.cpp", "gen/fn_00100000.cpp", "gen/fn_00100068.cpp"};
    const std::filesystem::path root = std::filesystem::path("C:\\src") / "recomp";

    const std::string a = game_cmakelists(tus_a, root, "hello");
    const std::string b = game_cmakelists(tus_b, root, "hello");
    CHECK(a == b);  // order, duplicates and slash style do not matter

    CHECK(a.find("cmake_minimum_required(VERSION 3.25)\n") != std::string::npos);
    CHECK(a.find("project(hello C CXX)\n") != std::string::npos);
    CHECK(a.find("set(RECOMP_ROOT \"C:/src/recomp\" CACHE PATH") != std::string::npos);
    CHECK(a.find("include(${RECOMP_ROOT}/cmake/game.cmake)\n") != std::string::npos);
    CHECK(a.find("recomp_game(hello SOURCES\n") != std::string::npos);
    CHECK(a.find("\\") == std::string::npos);

    // Every emitted TU plus the two fixed ones, each exactly once, in sorted order.
    const std::vector<std::string> expected = {"gen/dispatch_table.cpp", "gen/fn_00100000.cpp", "gen/fn_00100068.cpp",
                                              "gen/fn_001000f0.cpp", "gen/image.cpp"};
    size_t last = 0;
    for (const std::string& tu : expected) {
        const std::string line = "  " + tu + "\n";
        CHECK(count_of(a, line) == 1);
        const size_t pos = a.find(line);
        CHECK(pos > last);
        last = pos;
    }
    CHECK(count_of(a, "gen/") == expected.size());

    // A different title or root changes exactly those lines.
    const std::string c = game_cmakelists(tus_b, "/work", "other");
    CHECK(c.find("project(other C CXX)\n") != std::string::npos);
    CHECK(c.find("recomp_game(other SOURCES\n") != std::string::npos);
    CHECK(c.find("set(RECOMP_ROOT \"/work\" CACHE PATH") != std::string::npos);
    CHECK(count_of(c, "gen/") == expected.size());
}

TEST_CASE("link: find_recomp_root locates the checkout from the test executable") {
    const std::filesystem::path root = find_recomp_root();
    REQUIRE_FALSE(root.empty());
    CHECK(is_recomp_root(root));
    CHECK(std::filesystem::is_regular_file(root / "cmake" / "game.cmake"));
    CHECK(std::filesystem::is_regular_file(root / "runtime" / "src" / "main_stub.cpp"));
    // The same checkout the tests were compiled from.
    CHECK(std::filesystem::equivalent(root, RECOMP_SOURCE_DIR));
    CHECK_FALSE(is_recomp_root(root / "cmake"));
    CHECK_FALSE(is_recomp_root(root / "does-not-exist"));
}

TEST_CASE("link: link_sources refuses bad input without running a build") {
    Target t;
    REQUIRE(target_from_triple("x86_64-linux", RECOMP_SOURCE_DIR, t));
    LinkOptions o;
    o.recomp_root = RECOMP_SOURCE_DIR;
    o.out_dir = std::filesystem::temp_directory_path() / "recomp-link-test-nonexistent";
    o.title = "bad title";
    LinkResult r = link_sources({}, t, o);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("title") != std::string::npos);

    o.title = "hello";
    o.recomp_root = RECOMP_SOURCE_DIR / "cmake";
    r = link_sources({}, t, o);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("not a recomp checkout") != std::string::npos);

    o.recomp_root = RECOMP_SOURCE_DIR;
    Target bogus = t;
    bogus.toolchain_file = RECOMP_SOURCE_DIR / "cmake" / "toolchain-nope.cmake";
    r = link_sources({}, bogus, o);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("toolchain file") != std::string::npos);
}

TEST_CASE("link: an EmitResult's TU list is normalized to out_dir-relative gen/ paths") {
    Target t;
    REQUIRE(target_from_triple("x86_64-linux", RECOMP_SOURCE_DIR, t));
    LinkOptions o;
    o.recomp_root = RECOMP_SOURCE_DIR;
    o.title = "hello";
    o.out_dir = std::filesystem::temp_directory_path() / "recomp-link-test-emit";
    std::filesystem::remove_all(o.out_dir);
    std::filesystem::create_directories(o.out_dir / "gen");
    // The two fixed TUs exist; the function TU deliberately does not, so link must stop at the
    // missing-file check (before any cmake run) and name it by its normalized relative path.
    for (const char* name : {"dispatch_table.cpp", "image.cpp"}) {
        std::FILE* f = std::fopen((o.out_dir / "gen" / name).string().c_str(), "wb");
        REQUIRE(f);
        std::fclose(f);
    }

    emit::EmitResult failed;
    failed.error = "boom";
    LinkResult r = recomp::link::link(failed, t, o);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("boom") != std::string::npos);

    emit::EmitResult er;
    er.ok = true;
    er.tus = {std::filesystem::absolute(o.out_dir) / "gen" / "fn_00100000.cpp", "gen/dispatch_table.cpp", "image.cpp",
              "gen/manifest.json"};
    r = recomp::link::link(er, t, o);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("'gen/fn_00100000.cpp' is missing") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(o.out_dir / "CMakeLists.txt"));
    std::filesystem::remove_all(o.out_dir);

    // What emit() actually returns for a cwd-relative --out: out_dir joined with gen/<file>.
    o.out_dir = "recomp-link-test-emit-rel";
    std::filesystem::remove_all(o.out_dir);
    std::filesystem::create_directories(o.out_dir / "gen");
    for (const char* name : {"dispatch_table.cpp", "image.cpp"}) {
        std::FILE* f = std::fopen((o.out_dir / "gen" / name).string().c_str(), "wb");
        REQUIRE(f);
        std::fclose(f);
    }
    er.tus = {o.out_dir / "gen" / "fn_00100000.cpp", o.out_dir / "gen" / "dispatch_table.cpp",
              o.out_dir / "gen" / "image.cpp", o.out_dir / "gen" / "manifest.json"};
    r = recomp::link::link(er, t, o);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("'gen/fn_00100000.cpp' is missing") != std::string::npos);
    std::filesystem::remove_all(o.out_dir);
}
