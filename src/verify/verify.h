// Stage 7: verify. At M0 two checks exist: (a) the game's captured stdout is byte for byte the
// target's `.expected` file, and (b) determinism: two headless runs produce identical stdout and
// an identical trace.json (the seed of the M2 `--deterministic` gate; hello must already hold).
// M2.5 adds (c) PLAN.md 7(d): N `--deterministic` runs write byte-identical hash.json files
// (per-frame state hashes + the final SHA-256s, runtime/include/recomp/state_hash.h), and the
// first differing frame is reported. Conformance, differential fuzzing and the Play! oracle
// (PLAN.md stage 7) arrive at M1-M3.
//
// No exceptions: every check returns a report whose `detail` explains a failure.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace recomp::verify {

struct VerifyReport {
    bool pass = false;
    /// Empty on success; on failure the first differing byte offset and both lines around it.
    std::string detail;
};

/// Byte compare of `captured_stdout` against `expected`. Fails when either file is unreadable.
VerifyReport verify_stdout(const std::filesystem::path& captured_stdout, const std::filesystem::path& expected);

/// Runs `binary` `runs` times (`--headless --trace <work_dir>/run<i>.trace.json`, stdout to
/// `<work_dir>/run<i>.stdout`) and compares every run's stdout and trace JSON byte for byte
/// against the first. `runs` < 2 is treated as 2.
VerifyReport verify_determinism(const std::filesystem::path& binary, const std::filesystem::path& work_dir,
                                int runs = 2);

/// PLAN.md 7(d): `runs` runs of `binary`, each
///   <binary> --headless [--frames N] --trace <run>/trace.json --deterministic
///            --hash-out <run>/hash.json --host-dir <run>/host [--no-translate]
///            [--mc-dir <run>/memcard] [extra_args]
/// with <run> = <work_dir>/run<i> and <run>/host a fresh copy of `host_dir` (an empty directory
/// when `host_dir` is empty), so a guest that writes to host: starts from the same files every
/// time; likewise every run gets its own empty memory card folder (M4.3) unless `extra_args`
/// names an `--mc-dir`. Every hash.json must equal run 1's byte for byte, and every exit code run 1's.
struct DeterminismOptions {
    std::filesystem::path binary;
    std::filesystem::path work_dir;
    int runs = 3;           // < 2 is treated as 2
    std::uint64_t frames = 0;  // --frames N; 0 = until the guest exits
    bool no_translate = false;
    std::filesystem::path host_dir;
    std::vector<std::string> extra_args;
    /// Each run also gets `--audio-wav <work_dir>/runN/audio.wav` (M4.2).
    bool audio_wav = false;
    int timeout_seconds = 600;  // wall-clock cap per run
    /// Runs executed at the same time (Linux host tool only; each run is one single-threaded
    /// process). 1 = one after another.
    int jobs = 1;
};

struct DeterminismReport {
    bool pass = false;
    std::string detail;  // empty on success
    /// Per run: exit status, stdout capture, hash.json path (index 0 = run 1).
    std::vector<int> exit_codes;
    std::vector<std::filesystem::path> stdout_paths;
    std::vector<std::filesystem::path> hash_paths;
    std::vector<std::filesystem::path> trace_paths;
    /// When the hash files differ: the first differing frame record's VBLANK number, or 0 when
    /// only the final record (or the header) differs; -1 when they agree.
    long long first_diff_frame = -1;
    int first_diff_run = 0;  // the run (2..N) that differed from run 1
    /// From run 1's hash.json.
    std::uint64_t frame_records = 0;
    std::string final_state_sha256;
    std::string final_stdout_sha256;
};

DeterminismReport verify_determinism_hash(const DeterminismOptions& opts);

/// Compares two hash.json texts. Returns -1 when equal, else the VBLANK number of the first
/// differing frame record (0 when the frame lists agree and only the header/final record
/// differs). Exposed for the unit test.
long long hash_json_first_diff(const std::string& a, const std::string& b);

/// Reads "frames" count and the final record's two SHA-256 strings from a hash.json text.
/// False when it does not look like one.
bool hash_json_summary(const std::string& text, std::uint64_t& frame_records, std::string& state_sha256,
                       std::string& stdout_sha256);

/// Byte compare of two in-memory blobs; the report `detail` names the first differing offset
/// and the line of each side holding it. Exposed for the unit test and stage 8.
VerifyReport compare_bytes(const std::string& got, const std::string& want, const std::string& got_name,
                           const std::string& want_name);

}  // namespace recomp::verify
