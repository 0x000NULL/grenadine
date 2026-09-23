// Stage 6 (profile) unit tests: coverage arithmetic, the trace reader, and profile() driving a
// stand-in "game" (a shell script that behaves like a linked binary: honours --trace, prints to
// stdout, exits with a code). Running a real linked game is the e2e test's job.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "profile/profile.h"
#include "recomp/trace.h"

using namespace recomp;
using recomp::profile::coverage;
using recomp::profile::load_trace;
using recomp::profile::ProfileOptions;
using recomp::profile::ProfileResult;
namespace prof = recomp::profile;

namespace {

namespace fs = std::filesystem;

bool write_file(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

std::string read_file(const fs::path& path) {
    std::string out;
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return out;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        out.append(buf, n);
        if (n < sizeof buf) break;
    }
    std::fclose(f);
    return out;
}

/// A fake game: parses `--trace <path>` like main_stub.cpp, prints `stdout_text`, writes
/// `trace_json` to the trace path and exits with `exit_code`.
fs::path write_fake_game(const fs::path& dir, const std::string& stdout_text, const std::string& trace_json,
                         int exit_code) {
    const fs::path script = dir / "fake-game.sh";
    std::string s;
    s += "#!/bin/sh\n";
    s += "t=\n";
    s += "while [ $# -gt 0 ]; do\n";
    s += "  case \"$1\" in --trace) shift; t=\"$1\";; esac\n";
    s += "  shift\n";
    s += "done\n";
    s += "printf '%s' '" + stdout_text + "'\n";
    s += "echo 'fake game stderr' >&2\n";
    if (!trace_json.empty()) s += "[ -n \"$t\" ] && printf '%s' '" + trace_json + "' > \"$t\"\n";
    s += "exit " + std::to_string(exit_code) + "\n";
    REQUIRE(write_file(script, s));
    std::error_code ec;
    fs::permissions(script, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ec);
    REQUIRE_FALSE(ec);
    return script;
}

}  // namespace

TEST_CASE("profile: coverage is translated / total, 0 for an empty trace") {
    rt::Trace t;
    CHECK(coverage(t) == 0.0);
    t.cycles_total = 100;
    t.cycles_translated = 0;
    CHECK(coverage(t) == 0.0);
    t.cycles_translated = 75;
    CHECK(coverage(t) == doctest::Approx(0.75));
    t.cycles_translated = 100;
    CHECK(coverage(t) == doctest::Approx(1.0));
    t.cycles_total = 6969;
    t.cycles_translated = 6965;
    CHECK(coverage(t) == doctest::Approx(6965.0 / 6969.0));
    CHECK(coverage(t) >= 0.999);
    t.cycles_total = 0;
    t.cycles_translated = 5;  // nonsense input never divides by zero
    CHECK(coverage(t) == 0.0);
}

TEST_CASE("profile: load_trace reads the cycle counters the runtime reader skips") {
    const fs::path dir = fs::temp_directory_path() / "recomp-profile-test-load";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));
    const fs::path path = dir / "trace.json";

    // Exactly what runtime/src/trace.cpp writes.
    REQUIRE(write_file(path, "{\"cycles_total\":6969,\"cycles_translated\":6965,\"interp_entries\":[1048664,1048672],"
                             "\"indirect_misses\":[],\"vu_uploads\":[],\"dyn_code\":[]}\n"));
    rt::Trace t;
    REQUIRE(load_trace(path, t));
    CHECK(t.cycles_total == 6969);
    CHECK(t.cycles_translated == 6965);
    CHECK(t.interp_entries == std::vector<u32>{0x00100058, 0x00100060});
    CHECK(t.indirect_misses.empty());

    // Whitespace tolerated, absent counters read as 0, pc lists still land.
    REQUIRE(write_file(path, "{ \"interp_entries\" : [ 8 ] ,\n \"cycles_translated\" : 3 }"));
    REQUIRE(load_trace(path, t));
    CHECK(t.cycles_total == 0);
    CHECK(t.cycles_translated == 3);
    CHECK(t.interp_entries == std::vector<u32>{8});
    CHECK(coverage(t) == 0.0);

    // Malformed counter or not a JSON object: failure, never a crash.
    REQUIRE(write_file(path, "{\"cycles_total\":\"lots\"}"));
    CHECK_FALSE(load_trace(path, t));
    REQUIRE(write_file(path, "[]"));
    CHECK_FALSE(load_trace(path, t));
    CHECK_FALSE(load_trace(dir / "missing.json", t));
    fs::remove_all(dir);
}

TEST_CASE("profile: profile() runs the binary, captures stdout/stderr, parses the trace and exit code") {
    const fs::path dir = fs::temp_directory_path() / "recomp-profile-test-run";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));
    const std::string trace_json =
        "{\"cycles_total\":100,\"cycles_translated\":75,\"interp_entries\":[16,32],\"indirect_misses\":[48],"
        "\"vu_uploads\":[],\"dyn_code\":[]}";
    const fs::path game = write_fake_game(dir, "hi\n", trace_json, 3);

    ProfileOptions o;
    o.binary = game;
    o.trace_path = dir / "prof" / "round1.trace.json";
    o.stdout_capture = dir / "prof" / "round1.stdout";
    o.frames = 2;
    const ProfileResult r = prof::profile(o);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.exit_code == 3);
    CHECK(r.coverage == doctest::Approx(0.75));
    CHECK(r.trace.cycles_total == 100);
    CHECK(r.trace.cycles_translated == 75);
    CHECK(r.trace.interp_entries == std::vector<u32>{16, 32});
    CHECK(r.trace.indirect_misses == std::vector<u32>{48});
    CHECK(read_file(o.stdout_capture) == "hi\n");
    CHECK(read_file(fs::path(o.stdout_capture.string() + ".err")) == "fake game stderr\n");
    CHECK(read_file(o.trace_path) == trace_json);

    // Default capture path: <trace>.stdout. A stale trace from a previous run is removed first,
    // so a game that writes none is reported, not silently re-read.
    ProfileOptions o2;
    o2.binary = write_fake_game(dir, "again", "", 0);
    o2.trace_path = o.trace_path;
    const ProfileResult r2 = prof::profile(o2);
    CHECK_FALSE(r2.ok);
    CHECK(r2.exit_code == 0);
    CHECK(r2.error.find("no readable trace") != std::string::npos);
    CHECK(read_file(fs::path(o.trace_path.string() + ".stdout")) == "again");
    CHECK_FALSE(fs::exists(o.trace_path));

    // A missing binary or an empty trace path fails up front.
    ProfileOptions o3;
    o3.binary = dir / "does-not-exist";
    o3.trace_path = dir / "t.json";
    CHECK_FALSE(prof::profile(o3).ok);
    o3.binary = game;
    o3.trace_path.clear();
    CHECK_FALSE(prof::profile(o3).ok);
    fs::remove_all(dir);
}
