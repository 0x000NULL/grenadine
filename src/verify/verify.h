// Stage 7: verify. At M0 two checks exist: (a) the game's captured stdout is byte for byte the
// target's `.expected` file, and (b) determinism: two headless runs produce identical stdout and
// an identical trace.json (the seed of the M2 `--deterministic` gate; hello must already hold).
// Conformance, differential fuzzing and the Play! oracle (PLAN.md stage 7) arrive at M1-M3.
//
// No exceptions: every check returns a report whose `detail` explains a failure.
#pragma once
#include <filesystem>
#include <string>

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

/// Byte compare of two in-memory blobs; the report `detail` names the first differing offset
/// and the line of each side holding it. Exposed for the unit test and stage 8.
VerifyReport compare_bytes(const std::string& got, const std::string& want, const std::string& got_name,
                           const std::string& want_name);

}  // namespace recomp::verify
