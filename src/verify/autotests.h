// Stage 7 (a): the ps2autotests conformance runner behind `recomp verify --autotests <dir>`
// (STATUS.md M1.3, PLAN.md stage 7).
//
// For every <dir>/<group>/<name>.elf with a sibling <name>.expected, in each requested mode:
//   1. build it in this process: interp mode = ingest -> discover -> emit (no functions) -> link
//      an x86_64-linux binary; translated mode = the fixed-point loop of `recomp build`
//      (src/profile/loop.h: discover -> lift -> emit -> link -> profile -> merge the trace, up to
//      --rounds rounds, default 5), so the reported coverage is the post-loop coverage;
//   2. run it headless (`--headless --trace`) under a wall-clock timeout (default 60 s);
//   3. compare its stdout with the .expected byte for byte (LF; no normalisation of any kind).
// The results become a JSON report, a markdown table and one summary line
// `autotests: interp P/N translated P/N` (only the modes that ran).
//
// Tests run one after another; a translated build is itself a ninja build capped at `jobs`
// (CONTRIBUTING.md: never two builds at once, never more than -j3 in the shared Docker VM).
//
// No exceptions: failures are reported in the results, never thrown.
#pragma once
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace recomp::verify::autotests {

enum class Mode { Interp, Translated };

/// "interp" / "translated".
const char* mode_name(Mode m);

/// One conformance test: <dir>/<group>/<name>.elf plus its <name>.expected.
struct TestCase {
    std::string group;
    std::string name;
    std::filesystem::path elf;
    std::filesystem::path expected;
};

/// Every <dir>/<group>/<name>.elf that has a sibling <name>.expected, sorted by (group, name).
/// ELFs without an .expected and files directly in <dir> are ignored.
std::vector<TestCase> find_tests(const std::filesystem::path& dir);

/// The first line on which `got` and `want` differ (byte compare; nothing is normalised, so a
/// CR or a missing final newline is a difference).
struct FirstDiff {
    bool equal = true;
    /// 1-based line number of the first differing byte (counted in `want`); 0 when equal.
    size_t line = 0;
    /// That line of each side without its '\n'; "<end of output>" when the side ends before it.
    std::string want;
    std::string got;
};
FirstDiff first_diff(const std::string& got, const std::string& want);

/// What a builder produced for one (test, mode).
struct BuildOutcome {
    bool ok = false;
    std::string error;
    std::filesystem::path binary;
    /// Translated-mode detail for the report; 0 in interp mode.
    size_t functions = 0;
    size_t lifted = 0;
    size_t tus = 0;
    /// Translated mode: profile-loop rounds run, whether they reached a fixed point, and the
    /// coverage after each round (0 / false / empty in interp mode).
    int rounds_run = 0;
    bool fixed_point = false;
    std::vector<double> round_coverage;
};

/// How build_elf builds (the in-process pipeline).
struct BuildParams {
    std::filesystem::path recomp_root;  // the checkout holding cmake/game.cmake
    int jobs = 3;                       // ninja cap
    int translated_rounds = 5;          // profile-loop rounds (cap 5)
    int timeout_seconds = 60;           // wall-clock cap of one profile run
    int profile_frames = 600;           // frame budget of one profile run (LoopOptions)
    std::vector<std::string> profile_args;  // extra runtime options of the profile runs
};

/// Builds `elf` in `mode` under `work_dir` (created by the caller) for x86_64-linux: stages 1-5
/// with no translated function (interp), or the fixed-point profile loop of `recomp build`
/// (translated; a guest that exits non-zero still yields its round's trace). Shared by
/// pipeline_builder and the samples runner (verify/samples.h).
BuildOutcome build_elf(const std::filesystem::path& elf, Mode mode, const std::filesystem::path& work_dir,
                       const BuildParams& params);

/// Builds `tc` in `mode` under `work_dir` (created by the caller). The real one is
/// pipeline_builder(); the unit test passes stand-ins that write shell scripts.
using BuildFn = std::function<BuildOutcome(const TestCase& tc, Mode mode, const std::filesystem::path& work_dir)>;

/// The in-process pipeline against the recomp checkout `recomp_root`, ninja capped at `jobs`:
/// stages 1-5 for interp mode; for translated mode the profile loop (stages 2-6) with at most
/// `translated_rounds` rounds, each profile run capped at `timeout_seconds`.
BuildFn pipeline_builder(const std::filesystem::path& recomp_root, int jobs, int translated_rounds = 5,
                         int timeout_seconds = 60);

struct Result {
    std::string group;
    std::string name;
    Mode mode = Mode::Interp;
    bool built = false;
    std::string build_error;  // first line of the builder's error when !built
    /// The guest's exit status (the runtime's exit code; 124 = killed by the timeout); -1 when
    /// it never ran.
    int exit_code = -1;
    bool timed_out = false;
    bool pass = false;  // built, exit 0 and stdout == .expected byte for byte
    FirstDiff diff;     // stdout vs .expected (meaningful when the binary ran)
    /// Last non-empty line of the guest's stderr (the HLE's diagnostics; triage aid).
    std::string stderr_last;
    bool have_trace = false;
    double coverage = 0.0;  // cycles_translated / cycles_total from the run's trace
    double build_seconds = 0.0;
    double run_seconds = 0.0;
    size_t functions = 0;
    size_t lifted = 0;
    int rounds_run = 0;  // translated mode: profile-loop rounds (BuildOutcome)
    bool fixed_point = false;
    std::vector<double> round_coverage;
};

struct Options {
    std::filesystem::path dir;  // holds <group>/<name>.elf + .expected
    std::filesystem::path out;  // work tree and reports: <out>/<mode>/<group>/..., <out>/autotests.{json,md}
    std::vector<Mode> modes{Mode::Interp};
    int timeout_seconds = 60;
};

/// Runs an already built `binary` for `tc` (stdout/stderr/trace under `work_dir`) and fills the
/// run fields of `r` (exit, timeout, pass, diff, coverage, run seconds). `r.built` must be set.
void run_built(const TestCase& tc, const std::filesystem::path& binary, const std::filesystem::path& work_dir,
               int timeout_seconds, Result& r);

/// Every test of `opts.dir` in every mode of `opts.modes` (all tests of the first mode, then the
/// next mode), built with `build`. One progress line per result goes to `progress` (may be null).
std::vector<Result> run_all(const Options& opts, const BuildFn& build, std::FILE* progress);

/// Passing and total counts of one mode in `results`.
struct Tally {
    size_t pass = 0;
    size_t total = 0;
};
Tally tally(const std::vector<Result>& results, Mode mode);

/// `autotests: interp P/N translated P/N`, listing only the modes present in `results`, in the
/// order interp, translated.
std::string summary_line(const std::vector<Result>& results);

/// JSON report: {"summary": {...}, "results": [{group, test, mode, built, build_error, exit,
/// timed_out, pass, first_diff: {line, expected, got} | null, coverage | null, build_seconds,
/// run_seconds, functions, lifted, rounds_run, fixed_point, round_coverage}, ...]}. Deterministic
/// apart from the two timing fields.
std::string report_json(const std::vector<Result>& results);

/// Markdown table with one row per result (group, test, mode, exit, pass, first diff, coverage,
/// build s, run s, rounds) followed by the summary line.
std::string report_markdown(const std::vector<Result>& results);

}  // namespace recomp::verify::autotests
