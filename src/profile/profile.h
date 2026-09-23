// Stage 6: profile. Runs a linked game binary headless with the trace recorder on, loads the
// trace.json it writes and reports coverage = cycles in translated code / total cycles. The CLI's
// fixed-point loop (src/cli/main.cpp, `recomp build --rounds N`) feeds the trace back into stage
// 2 until the inventory stops growing.
//
// Profiling only ever runs a Linux binary inside the build container: for `--target
// x86_64-windows` the build first produces an x86_64-linux build of the same title for the
// profile rounds and cross-links Windows once from the converged inventory (DECISIONS.md #10).
//
// No exceptions: every entry point returns a result whose `error` explains a failure.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

#include "recomp/trace.h"

namespace recomp::profile {

struct ProfileOptions {
    /// The game binary to run (x86_64-linux).
    std::filesystem::path binary;
    /// Where the game writes its trace (`--trace <path>`); the parent directory is created.
    std::filesystem::path trace_path;
    /// `--frames N` handed to the game when > 0 (the runtime stops at the N-th VBLANK since M2.2).
    /// 0 = no limit. The profile loop passes its frame budget here (LoopOptions::profile_frames,
    /// M2.5), so a program that never ends still stops cleanly with a trace.
    int frames = 0;
    /// Further runtime options appended after the standard ones, one argv entry each (e.g.
    /// `--host-dir <dir>`, `--no-translate`, `--hash-out <path>`). Must not contain '"'.
    std::vector<std::string> extra_args;
    /// Scripted-input file. Accepted, unused at M0 (the runtime has no input yet).
    std::filesystem::path input_script;
    /// The game's stdout goes here byte for byte (stage 7 compares it against `.expected`);
    /// stderr goes to `<stdout_capture>.err`. Empty = `<trace_path>.stdout`.
    std::filesystem::path stdout_capture;
    /// Wall-clock cap for one run, enforced with /usr/bin/timeout when it exists (Linux).
    int timeout_seconds = 120;
};

struct ProfileResult {
    bool ok = false;
    std::string error;
    /// The recorded trace, including cycles_total / cycles_translated (which the runtime's
    /// tolerant reader skips; this stage parses them itself).
    rt::Trace trace;
    /// The game's exit status (0 = the guest exited cleanly).
    int exit_code = 0;
    /// cycles_translated / cycles_total; 0 when cycles_total is 0.
    double coverage = 0.0;
};

/// Runs `<binary> --headless [--frames N] --trace <trace_path> [extra_args]` with stdout/stderr redirected to
/// the capture files, then loads the trace. `ok` is false when the binary could not be started
/// or the trace could not be read (a non-zero `exit_code` alone is not a failure: it is the
/// guest's exit status, reported for the caller to judge).
ProfileResult profile(const ProfileOptions& opts);

/// cycles_translated / cycles_total of a trace; 0 when cycles_total is 0.
double coverage(const rt::Trace& trace);

/// Reads a trace.json completely: the pc lists via rt::trace_load_json plus cycles_total and
/// cycles_translated (absent = 0). False when the file cannot be read or parsed.
bool load_trace(const std::filesystem::path& path, rt::Trace& out);

}  // namespace recomp::profile
