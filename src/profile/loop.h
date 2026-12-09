// Stage 2-6 fixed-point loop (pipeline stage 6), shared by `recomp build` (src/cli/main.cpp) and
// the ps2autotests runner's translated mode (src/verify/autotests.cpp), so both report the same
// post-loop coverage.
//
// Round r (1 <= r <= rounds, cap 5): discover (seeded by `prior` and everything earlier rounds
// learned) -> lift every function (non-liftable ones run in the interpreter; `strict` fails
// instead) -> emit into <out_dir>/gen -> link an x86_64-linux binary -> profile it headless ->
// merge the trace back into the inventory. The loop stops at a fixed point (the trace taught
// discover nothing) or when coverage is >= 99.9% with no new interpreter entries.
// `no_translate` lifts nothing, so there is exactly one round.
//
// Rebuild cost: emit rewrites only files whose text changed (emit.h), so a round recompiles just
// the functions whose block set changed plus the dispatch table; everything else is up to date
// for ninja (and a ccache hit when a file comes back with earlier content).
//
// No exceptions: the result's `error` explains a failure.
#pragma once
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "discover/inventory.h"
#include "emit/emit.h"
#include "ingest/ingest.h"
#include "link/link.h"
#include "profile/profile.h"

namespace recomp::profile {

struct LoopOptions {
    /// out/<title>: gen/, profile/round<r>.{trace.json,stdout}, the link log and the binary.
    std::filesystem::path out_dir;
    std::string title;
    int rounds = 5;  // capped at 5
    bool no_translate = false;
    bool strict = false;
    /// The Linux target and link options (build_dir, recomp_root, jobs) for the profiled build.
    link::Target target;
    link::LinkOptions link;
    /// Seed inventory (the previous build's inventory.json); may be null.
    const Inventory* prior = nullptr;
    /// Wall-clock cap for one profile run (seconds).
    int timeout_seconds = 120;
    /// Frame budget of every profile run (M2.5): `--frames N`, so the run stops cleanly at the
    /// N-th virtual VBLANK start (N * 1001/60000 s of guest time) with its trace written, also for
    /// a program that never ends. 0 = no budget (the run ends when the guest exits or the wall-clock
    /// cap kills it, which leaves no trace). Default 600 frames = 10.01 s of guest time.
    int profile_frames = 600;
    /// Extra runtime options for every profile run (ProfileOptions::extra_args), e.g. the host:
    /// directory a test's spec names. Runtime flags only. Without an `--mc-dir` here, round r
    /// gets `--mc-dir <out_dir>/profile/round<r>.memcard`, emptied first (M4.3): every round
    /// starts from an empty memory card and nothing is written beside a packaged binary.
    std::vector<std::string> profile_args;
    /// false: a guest exit status != 0 ends the loop with an error (`recomp build`). true: the
    /// round's trace is used as usual and the status is reported (the autotests runner, where a
    /// test that stops early still has a coverage figure).
    bool allow_guest_failure = false;
    /// Progress lines ("discover: ...", "round r: ..."); may be null.
    std::FILE* log = stderr;
};

struct RoundStats {
    int round = 0;
    size_t functions = 0;
    size_t lifted = 0;
    double coverage = 0.0;
    size_t new_entries = 0;
    int exit_code = 0;
    double seconds = 0.0;  // wall time of the whole round (discover .. profile)
};

struct LoopResult {
    bool ok = false;
    std::string error;
    /// What the last round built from, and that plus the last round's trace (the next build's
    /// prior; equal to `inv` when no round merged a trace).
    Inventory inv;
    Inventory final_inv;
    size_t lifted = 0;
    emit::EmitResult emitted;
    link::LinkResult linked;
    ProfileResult prof;  // last round
    std::filesystem::path last_stdout;
    std::filesystem::path last_trace_path;
    int rounds_run = 0;
    bool fixed_point = false;
    std::vector<RoundStats> rounds;
};

/// Interpreter entries of `trace` that are not already a block start of some function in
/// `inv`: the code the profile round found that the inventory did not know.
size_t new_entries(const Inventory& inv, const rt::Trace& trace);

/// Runs rounds until the fixed point / the coverage stop / `opts.rounds`.
LoopResult run_loop(const Image& image, const LoopOptions& opts);

}  // namespace recomp::profile
