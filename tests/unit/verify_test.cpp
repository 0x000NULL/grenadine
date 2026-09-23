// Stage 7 (verify) unit tests: the byte compare behind --expect and the determinism check, the
// latter driven by stand-in "games" (shell scripts) that either behave the same twice or leak
// their pid into stdout.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <filesystem>
#include <string>

#include "verify/verify.h"

using namespace recomp;
using namespace recomp::verify;

namespace {

namespace fs = std::filesystem;

bool write_file(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

/// A fake game that prints `stdout_text` (shell-expanded, so `$$` becomes the pid) and writes a
/// trace whose interp_entries hold `trace_body` (also shell-expanded) to the --trace path.
fs::path write_fake_game(const fs::path& path, const std::string& stdout_text, const std::string& trace_body) {
    std::string s;
    s += "#!/bin/sh\n";
    s += "t=\n";
    s += "while [ $# -gt 0 ]; do\n";
    s += "  case \"$1\" in --trace) shift; t=\"$1\";; esac\n";
    s += "  shift\n";
    s += "done\n";
    s += "printf '%s\\n' \"" + stdout_text + "\"\n";
    s += "printf '{\"cycles_total\":10,\"cycles_translated\":10,\"interp_entries\":[%s],\"indirect_misses\":[]}' \"" +
         trace_body + "\" > \"$t\"\n";
    s += "exit 0\n";
    REQUIRE(write_file(path, s));
    std::error_code ec;
    fs::permissions(path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add,
                    ec);
    REQUIRE_FALSE(ec);
    return path;
}

}  // namespace

TEST_CASE("verify: equal files pass, differing files fail with the first differing offset") {
    const fs::path dir = fs::temp_directory_path() / "recomp-verify-test-stdout";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));
    const fs::path got = dir / "got.txt";
    const fs::path want = dir / "want.txt";

    REQUIRE(write_file(got, "hello\nworld\n"));
    REQUIRE(write_file(want, "hello\nworld\n"));
    VerifyReport r = verify_stdout(got, want);
    CHECK(r.pass);
    CHECK(r.detail.empty());

    // Same length, one byte off inside the second line.
    REQUIRE(write_file(got, "hello\nwOrld\n"));
    r = verify_stdout(got, want);
    CHECK_FALSE(r.pass);
    CHECK(r.detail.find("differs at byte 7") != std::string::npos);
    CHECK(r.detail.find("got: wOrld") != std::string::npos);
    CHECK(r.detail.find("want: world") != std::string::npos);

    // A prefix: the difference is at the shorter file's end.
    REQUIRE(write_file(got, "hello\n"));
    r = verify_stdout(got, want);
    CHECK_FALSE(r.pass);
    CHECK(r.detail.find("differs at byte 6") != std::string::npos);
    CHECK(r.detail.find("got: <end of file>") != std::string::npos);
    CHECK(r.detail.find("want: world") != std::string::npos);

    // CRLF vs LF is a difference (the whole point of binary-mode stdout on Windows), and the
    // control byte is rendered visibly.
    REQUIRE(write_file(got, "hello\r\nworld\r\n"));
    r = verify_stdout(got, want);
    CHECK_FALSE(r.pass);
    CHECK(r.detail.find("differs at byte 5") != std::string::npos);
    CHECK(r.detail.find("\\x0d") != std::string::npos);

    // Empty vs empty passes; a missing file never does.
    REQUIRE(write_file(got, ""));
    REQUIRE(write_file(want, ""));
    CHECK(verify_stdout(got, want).pass);
    CHECK_FALSE(verify_stdout(got, dir / "missing").pass);
    CHECK_FALSE(verify_stdout(dir / "missing", want).pass);

    // compare_bytes is the pure core.
    const VerifyReport c = compare_bytes("abc", "abd", "left", "right");
    CHECK_FALSE(c.pass);
    CHECK(c.detail.find("differs at byte 2") != std::string::npos);
    CHECK(c.detail.find("left: abc") != std::string::npos);
    CHECK(c.detail.find("right: abd") != std::string::npos);
    CHECK(compare_bytes("", "", "a", "b").pass);
    fs::remove_all(dir);
}

TEST_CASE("verify: determinism passes for a stable game and fails when stdout carries the pid") {
    const fs::path dir = fs::temp_directory_path() / "recomp-verify-test-det";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));

    const fs::path stable = write_fake_game(dir / "stable.sh", "same every time", "1,2,3");
    VerifyReport r = verify_determinism(stable, dir / "stable-work");
    CHECK_MESSAGE(r.pass, r.detail);
    CHECK(fs::is_regular_file(dir / "stable-work" / "run1.stdout"));
    CHECK(fs::is_regular_file(dir / "stable-work" / "run2.stdout"));
    CHECK(fs::is_regular_file(dir / "stable-work" / "run1.trace.json"));
    CHECK(fs::is_regular_file(dir / "stable-work" / "run2.trace.json"));

    // Three runs are fine too.
    r = verify_determinism(stable, dir / "stable-work3", 3);
    CHECK_MESSAGE(r.pass, r.detail);
    CHECK(fs::is_regular_file(dir / "stable-work3" / "run3.trace.json"));

    // $$ is the shell's pid: different on every run, so stdout differs.
    const fs::path pid_out = write_fake_game(dir / "pid-stdout.sh", "pid $$", "1");
    r = verify_determinism(pid_out, dir / "pid-stdout-work");
    CHECK_FALSE(r.pass);
    CHECK(r.detail.find("stdout not deterministic") != std::string::npos);

    // Same stdout, but the trace carries the pid.
    const fs::path pid_trace = write_fake_game(dir / "pid-trace.sh", "steady", "$$");
    r = verify_determinism(pid_trace, dir / "pid-trace-work");
    CHECK_FALSE(r.pass);
    CHECK(r.detail.find("trace.json not deterministic") != std::string::npos);

    // A binary that cannot run is a failure with a reason, never a pass.
    r = verify_determinism(dir / "missing", dir / "missing-work");
    CHECK_FALSE(r.pass);
    CHECK_FALSE(r.detail.empty());
    fs::remove_all(dir);
}
