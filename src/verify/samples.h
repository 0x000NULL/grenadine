// Stage 7: the ps2sdk samples runner behind `recomp verify --samples <dir>` (STATUS.md M2.6),
// modelled on the ps2autotests runner (verify/autotests.h).
//
// A sample is <dir>/<name>.elf with a run spec <dir>/<name>.run. The spec is generic per-target
// test metadata (like an .expected file) and holds runtime options only, one `key = value` per
// line, `#` starts a comment:
//   frames = N    `--frames N` for every run (0 or absent = until the guest exits)
//   host = <dir>  the host: directory, relative to <dir>; every run gets a fresh copy of it
//                 (absent = a fresh empty directory)
//   pad = <file>  `--pad-script <file>` (relative to <dir>; M4.1, docs/pad-script.md) for every run,
//                 the profile runs of a translated build included (absent = no input)
//   audio = wav   every determinism run also writes its audio output with `--audio-wav`, to
//                 runN/audio.wav next to its hash.json (M4.2, ps2/iop/audio.h; absent = no dump;
//                 the output is in the state hash either way)
// Any other key is an error. <dir>/<name>.expected, when it exists, is the expected stdout (byte
// for byte, LF, nothing normalised).
//
// Every run (determinism runs and the profile runs of a translated build) also gets a fresh, empty
// memory card folder (`--mc-dir`, M4.3), so a sample that saves always starts from an empty card.
// Per sample and mode:
//   1. build it in this process (verify/autotests.h build_elf: interp = stages 1-5 with no
//      translated function; translated = the fixed-point profile loop, whose profile runs use the
//      spec's frames and a copy of its host directory);
//   2. run it `runs` times (default 3) with `--deterministic --hash-out` (verify.h
//      verify_determinism_hash; interp mode adds --no-translate) and require byte-identical
//      hash.json files and exit codes;
//   3. compare run 1's stdout with the .expected, when there is one.
// A sample passes when it built, every run exited 0, the runs were deterministic and the stdout
// matched (or there is no .expected). Output: a JSON report, a markdown table and the summary
// line `samples: interp P/N translated P/N`.
//
// No exceptions: failures are reported in the results, never thrown.
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "verify/autotests.h"

namespace recomp::verify::samples {

using autotests::Mode;

struct Spec {
    std::uint64_t frames = 0;
    std::filesystem::path host;  // absolute or empty
    std::filesystem::path pad;   // pad script; absolute or empty
    bool audio_wav = false;      // `audio = wav`
};

/// Parses a .run file's text. `base` resolves a relative `host`. False with `error` on an unknown
/// key, a malformed line or a bad number.
bool parse_spec(const std::string& text, const std::filesystem::path& base, Spec& out, std::string& error);

struct Sample {
    std::string name;
    std::filesystem::path elf;
    std::filesystem::path spec_file;
    std::filesystem::path expected;  // empty when there is none
};

/// Every <dir>/<name>.elf with a sibling <name>.run, sorted by name.
std::vector<Sample> find_samples(const std::filesystem::path& dir);

struct Result {
    std::string name;
    Mode mode = Mode::Interp;
    bool built = false;
    std::string error;  // first line of a spec, build or run error
    std::uint64_t frames = 0;
    int runs = 0;
    std::vector<int> exit_codes;
    bool exit_ok = false;         // every run exited 0
    bool deterministic = false;   // every hash.json equal to run 1's
    long long first_diff_frame = -1;
    bool have_expected = false;
    bool expected_ok = false;
    autotests::FirstDiff diff;
    std::uint64_t frame_records = 0;
    std::string state_sha256;   // run 1's final state
    std::string stdout_sha256;  // run 1's final stdout
    std::uint64_t stdout_bytes = 0;
    bool have_trace = false;
    double coverage = 0.0;  // run 1's trace (meaningful in translated mode)
    int rounds_run = 0;
    bool fixed_point = false;
    std::vector<double> round_coverage;
    double build_seconds = 0.0;
    double run_seconds = 0.0;
    std::string stderr_last;
    bool pass = false;
};

struct Options {
    std::filesystem::path dir;
    std::filesystem::path out;  // work tree + samples.{json,md}
    std::vector<Mode> modes{Mode::Interp};
    int runs = 3;
    int jobs = 3;               // ninja cap and parallel determinism runs
    int timeout_seconds = 600;  // per run
    int translated_rounds = 5;
};

/// Builds and runs every sample in every mode (all samples of the first mode, then the next).
/// One progress line per result goes to `progress` (may be null).
std::vector<Result> run_all(const Options& opts, const std::filesystem::path& recomp_root, std::FILE* progress);

autotests::Tally tally(const std::vector<Result>& results, Mode mode);
/// `samples: interp P/N translated P/N` (only the modes present).
std::string summary_line(const std::vector<Result>& results);
std::string report_json(const std::vector<Result>& results);
std::string report_markdown(const std::vector<Result>& results);

}  // namespace recomp::verify::samples
