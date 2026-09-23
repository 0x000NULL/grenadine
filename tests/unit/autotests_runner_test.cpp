// Conformance runner (src/verify/autotests.h, STATUS.md M1.3) unit tests: test discovery, the
// first-differing-line compare, and run_all + the reports, driven by a stand-in builder whose
// "games" are shell scripts (as in verify_test.cpp) so no real build is needed.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <filesystem>
#include <map>
#include <string>

#include "verify/autotests.h"

using namespace recomp::verify::autotests;

namespace {

namespace fs = std::filesystem;

bool write_file(const fs::path& path, const std::string& text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

/// A fake game: `body` (shell) produces stdout/exit; a trace with the given cycle counts is
/// written to the --trace path first, as the runtime does at exit.
fs::path write_fake_game(const fs::path& path, const std::string& body, int total, int translated) {
    std::string s;
    s += "#!/bin/sh\n";
    s += "t=\n";
    s += "while [ $# -gt 0 ]; do\n";
    s += "  case \"$1\" in --trace) shift; t=\"$1\";; esac\n";
    s += "  shift\n";
    s += "done\n";
    s += "printf '{\"cycles_total\":" + std::to_string(total) + ",\"cycles_translated\":" + std::to_string(translated) +
         ",\"interp_entries\":[],\"indirect_misses\":[]}' > \"$t\"\n";
    s += body + "\n";
    REQUIRE(write_file(path, s));
    std::error_code ec;
    fs::permissions(path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add,
                    ec);
    REQUIRE_FALSE(ec);
    return path;
}

const Result* find(const std::vector<Result>& rs, const std::string& group, const std::string& name, Mode m) {
    for (const Result& r : rs) {
        if (r.group == group && r.name == name && r.mode == m) return &r;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("autotests: first_diff names the first differing line of each side") {
    FirstDiff d = first_diff("a\nb\nc\n", "a\nb\nc\n");
    CHECK(d.equal);
    CHECK(d.line == 0);

    d = first_diff("a\nbX\nc\n", "a\nbY\nc\n");
    CHECK_FALSE(d.equal);
    CHECK(d.line == 2);
    CHECK(d.want == "bY");
    CHECK(d.got == "bX");

    // Output that stops early: the got side is at its end.
    d = first_diff("a\n", "a\nb\n");
    CHECK_FALSE(d.equal);
    CHECK(d.line == 2);
    CHECK(d.want == "b");
    CHECK(d.got == "<end of output>");

    // Extra output after the expected text.
    d = first_diff("a\nextra\n", "a\n");
    CHECK_FALSE(d.equal);
    CHECK(d.line == 2);
    CHECK(d.want == "<end of output>");
    CHECK(d.got == "extra");

    // Nothing is normalised: CRLF and a missing final newline are differences.
    d = first_diff("a\r\n", "a\n");
    CHECK_FALSE(d.equal);
    CHECK(d.line == 1);
    CHECK(d.got == "a\r");
    d = first_diff("a", "a\n");
    CHECK_FALSE(d.equal);
    CHECK(d.line == 1);
    CHECK(d.got == "<end of output>");

    CHECK(first_diff("", "").equal);
    d = first_diff("", "x\n");
    CHECK_FALSE(d.equal);
    CHECK(d.line == 1);
}

TEST_CASE("autotests: find_tests takes <group>/<name>.elf with a sibling .expected, sorted") {
    const fs::path dir = fs::temp_directory_path() / "recomp-autotests-find";
    fs::remove_all(dir);
    REQUIRE(write_file(dir / "g2" / "b.elf", "x"));
    REQUIRE(write_file(dir / "g2" / "b.expected", "x"));
    REQUIRE(write_file(dir / "g1" / "z.elf", "x"));
    REQUIRE(write_file(dir / "g1" / "z.expected", "x"));
    REQUIRE(write_file(dir / "g1" / "a.elf", "x"));
    REQUIRE(write_file(dir / "g1" / "a.expected", "x"));
    REQUIRE(write_file(dir / "g1" / "orphan.elf", "x"));        // no .expected: ignored
    REQUIRE(write_file(dir / "g1" / "only.expected", "x"));     // no .elf: ignored
    REQUIRE(write_file(dir / "top.elf", "x"));                  // not in a group: ignored
    REQUIRE(write_file(dir / "top.expected", "x"));
    REQUIRE(write_file(dir / "SHA256SUMS", "x"));

    const std::vector<TestCase> t = find_tests(dir);
    REQUIRE(t.size() == 3);
    CHECK(t[0].group == "g1");
    CHECK(t[0].name == "a");
    CHECK(t[1].group == "g1");
    CHECK(t[1].name == "z");
    CHECK(t[2].group == "g2");
    CHECK(t[2].name == "b");
    CHECK(t[2].elf == dir / "g2" / "b.elf");
    CHECK(t[2].expected == dir / "g2" / "b.expected");
    CHECK(find_tests(dir / "missing").empty());
    fs::remove_all(dir);
}

TEST_CASE("autotests: run_all builds, runs and compares every test in every mode; reports agree") {
    const fs::path dir = fs::temp_directory_path() / "recomp-autotests-run";
    fs::remove_all(dir);
    const fs::path tests = dir / "tests";
    // pass: exact output; diff: third line differs; crash: right output but exit 250; nobuild:
    // the builder fails; hang: sleeps past the timeout.
    REQUIRE(write_file(tests / "ee" / "pass.elf", "elf"));
    REQUIRE(write_file(tests / "ee" / "pass.expected", "one\ntwo\n"));
    REQUIRE(write_file(tests / "ee" / "diff.elf", "elf"));
    REQUIRE(write_file(tests / "ee" / "diff.expected", "l1\nl2\nl3 | want\nl4\n"));
    REQUIRE(write_file(tests / "ee" / "crash.elf", "elf"));
    REQUIRE(write_file(tests / "ee" / "crash.expected", "ok\n"));
    REQUIRE(write_file(tests / "fpu" / "nobuild.elf", "elf"));
    REQUIRE(write_file(tests / "fpu" / "nobuild.expected", "x\n"));
    REQUIRE(write_file(tests / "fpu" / "hang.elf", "elf"));
    REQUIRE(write_file(tests / "fpu" / "hang.expected", "x\n"));

    const std::map<std::string, std::string> bodies = {
        {"pass", "printf 'one\\ntwo\\n'; exit 0"},
        {"diff", "printf 'l1\\nl2\\nl3 | got\\nl4\\n'; exit 0"},
        {"crash", "printf 'ok\\n'; echo 'interp: unhandled syscall 60' >&2; exit 250"},
        {"hang", "exec sleep 30"},
    };
    int builds = 0;
    const BuildFn fake = [&](const TestCase& tc, Mode mode, const fs::path& work) -> BuildOutcome {
        ++builds;
        BuildOutcome b;
        if (tc.name == "nobuild") {
            b.error = "link: ninja failed\nsecond line";
            return b;
        }
        const int translated = mode == Mode::Translated ? 75 : 0;
        b.binary = write_fake_game(work / "game.sh", bodies.at(tc.name), 100, translated);
        b.ok = true;
        b.functions = 10;
        b.lifted = mode == Mode::Translated ? 9 : 0;
        return b;
    };

    Options opts;
    opts.dir = tests;
    opts.out = dir / "out";
    opts.modes = {Mode::Interp, Mode::Translated};
    opts.timeout_seconds = 1;
    const std::vector<Result> rs = run_all(opts, fake, nullptr);
    CHECK(builds == 10);
    REQUIRE(rs.size() == 10);
    // All tests of the first mode come first, each mode in find_tests order.
    CHECK(rs[0].mode == Mode::Interp);
    CHECK(rs[0].group == "ee");
    CHECK(rs[0].name == "crash");
    CHECK(rs[5].mode == Mode::Translated);

    const Result* pass = find(rs, "ee", "pass", Mode::Interp);
    REQUIRE(pass);
    CHECK(pass->built);
    CHECK(pass->pass);
    CHECK(pass->exit_code == 0);
    CHECK(pass->diff.equal);
    CHECK(pass->have_trace);
    CHECK(pass->coverage == doctest::Approx(0.0));
    CHECK(fs::is_regular_file(opts.out / "interp" / "ee" / "pass" / "run.stdout"));

    const Result* pass_t = find(rs, "ee", "pass", Mode::Translated);
    REQUIRE(pass_t);
    CHECK(pass_t->pass);
    CHECK(pass_t->coverage == doctest::Approx(0.75));
    CHECK(pass_t->lifted == 9);

    const Result* diff = find(rs, "ee", "diff", Mode::Interp);
    REQUIRE(diff);
    CHECK_FALSE(diff->pass);
    CHECK(diff->exit_code == 0);
    CHECK(diff->diff.line == 3);
    CHECK(diff->diff.want == "l3 | want");
    CHECK(diff->diff.got == "l3 | got");

    // Matching stdout is not enough: the guest must exit 0.
    const Result* crash = find(rs, "ee", "crash", Mode::Interp);
    REQUIRE(crash);
    CHECK_FALSE(crash->pass);
    CHECK(crash->exit_code == 250);
    CHECK(crash->diff.equal);
    CHECK(crash->stderr_last == "interp: unhandled syscall 60");

    const Result* nobuild = find(rs, "fpu", "nobuild", Mode::Translated);
    REQUIRE(nobuild);
    CHECK_FALSE(nobuild->built);
    CHECK_FALSE(nobuild->pass);
    CHECK(nobuild->exit_code == -1);
    CHECK(nobuild->build_error == "link: ninja failed");

#ifndef _WIN32
    if (fs::is_regular_file("/usr/bin/timeout")) {
        const Result* hang = find(rs, "fpu", "hang", Mode::Interp);
        REQUIRE(hang);
        CHECK_FALSE(hang->pass);
        CHECK(hang->timed_out);
        CHECK(hang->exit_code == 124);
        CHECK(hang->run_seconds < 20.0);
    }
#endif

    // 1 of 5 passes in each mode.
    CHECK(tally(rs, Mode::Interp).pass == 1);
    CHECK(tally(rs, Mode::Interp).total == 5);
    CHECK(tally(rs, Mode::Translated).pass == 1);
    CHECK(summary_line(rs) == "autotests: interp 1/5 translated 1/5");

    const std::string json = report_json(rs);
    CHECK(json.find("\"summary\": {\"interp\": {\"pass\": 1, \"total\": 5}, \"translated\": {\"pass\": 1, \"total\": 5}}") !=
          std::string::npos);
    CHECK(json.find("\"group\": \"ee\", \"test\": \"diff\", \"mode\": \"interp\"") != std::string::npos);
    CHECK(json.find("\"first_diff\": {\"line\": 3, \"expected\": \"l3 | want\", \"got\": \"l3 | got\"}") !=
          std::string::npos);
    CHECK(json.find("\"build_error\": \"link: ninja failed\"") != std::string::npos);
    CHECK(json.find("\"coverage\": 0.750000") != std::string::npos);
    CHECK(json.find("\"exit\": 250") != std::string::npos);

    const std::string md = report_markdown(rs);
    CHECK(md.find("| group | test | mode | exit | pass |") == 0);
    CHECK(md.find("| ee | pass | interp | 0 | yes |  | - |") != std::string::npos);
    CHECK(md.find("| ee | pass | translated | 0 | yes |  | 75.0% |") != std::string::npos);
    // '|' inside a line is escaped so the table keeps its columns.
    CHECK(md.find("L3: `l3 \\| want` / `l3 \\| got`") != std::string::npos);
    CHECK(md.find("| fpu | nobuild | translated | build failed | **no** | `link: ninja failed` |") != std::string::npos);
    CHECK(md.find("| ee | crash | interp | 250 | **no** |") != std::string::npos);
    CHECK(md.find("\nautotests: interp 1/5 translated 1/5\n") != std::string::npos);

    // A single mode reports only that mode.
    opts.modes = {Mode::Interp};
    opts.dir = dir / "none";
    CHECK(run_all(opts, fake, nullptr).empty());
    CHECK(summary_line({}) == "autotests: no tests");
    fs::remove_all(dir);
}

TEST_CASE("autotests: the profile-loop rounds of a translated build reach the result and both reports (M1.9)") {
    const fs::path dir = fs::temp_directory_path() / "recomp-autotests-rounds";
    fs::remove_all(dir);
    const fs::path tests = dir / "tests";
    REQUIRE(write_file(tests / "ee" / "pass.elf", "elf"));
    REQUIRE(write_file(tests / "ee" / "pass.expected", "one\n"));
    const BuildFn fake = [&](const TestCase&, Mode mode, const fs::path& work) -> BuildOutcome {
        BuildOutcome b;
        b.binary = write_fake_game(work / "game.sh", "printf 'one\n'; exit 0", 100, mode == Mode::Translated ? 99 : 0);
        b.ok = true;
        if (mode == Mode::Translated) {
            b.rounds_run = 2;
            b.fixed_point = true;
            b.round_coverage = {0.885, 0.99};
        }
        return b;
    };
    Options opts;
    opts.dir = tests;
    opts.out = dir / "out";
    opts.modes = {Mode::Interp, Mode::Translated};
    const std::vector<Result> rs = run_all(opts, fake, nullptr);
    REQUIRE(rs.size() == 2);
    CHECK(rs[0].rounds_run == 0);
    CHECK(rs[1].rounds_run == 2);
    CHECK(rs[1].fixed_point);
    REQUIRE(rs[1].round_coverage.size() == 2);
    CHECK(rs[1].coverage == doctest::Approx(0.99));

    const std::string md = report_markdown(rs);
    CHECK(md.find("| build s | run s | rounds |\n") != std::string::npos);
    CHECK(md.find("| ee | pass | interp | 0 | yes |  | - |") != std::string::npos);
    CHECK(md.find(" | - |\n") != std::string::npos);                    // interp: no loop
    CHECK(md.find(" | 2 fp (88.5% > 99.0%) |\n") != std::string::npos);  // translated
    const std::string json = report_json(rs);
    CHECK(json.find("\"rounds_run\": 2, \"fixed_point\": true, \"round_coverage\": [0.885000, 0.990000]") !=
          std::string::npos);
    CHECK(json.find("\"rounds_run\": 0, \"fixed_point\": false, \"round_coverage\": []") != std::string::npos);
    fs::remove_all(dir);
}
