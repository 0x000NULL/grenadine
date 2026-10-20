// Stage 2-6 fixed-point loop. See loop.h.
#include "profile/loop.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <system_error>
#include <utility>

#include "discover/discover.h"
#include "lift/ir.h"
#include "lift/r5900/lift.h"

namespace recomp::profile {

namespace {

namespace fs = std::filesystem;

std::string slashes(const fs::path& p) {
    std::string s = p.string();
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

/// Lifts every function of `inv` (none with no_translate); non-liftable ones are skipped with a
/// note (they run in the interpreter) unless `strict`, which returns false with `error` set.
bool lift_all(const Image& image, const Inventory& inv, bool no_translate, bool strict, std::FILE* log,
              std::vector<ir::IrFunction>& fns, size_t& lifted, std::string& error) {
    fns.clear();
    lifted = 0;
    if (no_translate) return true;
    ir::LiftOptions lopts;
    lopts.strict = strict;
    for (const Function& f : inv.functions) {
        ir::LiftInput in;
        in.entry = f.entry;
        in.end = f.end;
        in.name = f.name;
        in.blocks = f.blocks;
        ir::IrFunction fn = r5900::lift(image, in, lopts);
        if (!fn.liftable) {
            if (strict) {
                char buf[64];
                std::snprintf(buf, sizeof buf, " @0x%08x is not liftable: ", f.entry);
                error = f.name + buf + fn.reason;
                return false;
            }
            if (log) {
                std::fprintf(log, "lift: skipping %s @0x%08x (%s); it runs in the interpreter\n", f.name.c_str(), f.entry,
                             fn.reason.c_str());
            }
            continue;
        }
        ++lifted;
        fns.push_back(std::move(fn));
    }
    return true;
}

}  // namespace

size_t new_entries(const Inventory& inv, const rt::Trace& trace) {
    size_t n = 0;
    for (const u32 pc : trace.interp_entries) {
        bool known = false;
        for (const Function& f : inv.functions) {
            if (pc < f.entry || pc >= f.end) continue;
            known = std::binary_search(f.blocks.begin(), f.blocks.end(), pc);
            break;
        }
        if (!known) ++n;
    }
    return n;
}

LoopResult run_loop(const Image& image, const LoopOptions& opts) {
    LoopResult res;
    const int rounds = opts.no_translate ? 1 : std::clamp(opts.rounds, 1, 5);
    std::FILE* log = opts.log;

    Inventory prior;
    bool have_prior = opts.prior != nullptr;
    if (have_prior) prior = *opts.prior;
    rt::Trace last_trace;
    bool have_trace = false;
    bool have_merged = false;
    std::vector<ir::IrFunction> fns;

    for (int r = 1; r <= rounds; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        // Stage 2.
        res.inv = discover(image, have_prior ? &prior : nullptr, have_trace ? &last_trace : nullptr);
        if (log) std::fprintf(log, "discover: %s\n", discover_summary(res.inv).c_str());

        // Stage 3.
        if (!lift_all(image, res.inv, opts.no_translate, opts.strict, log, fns, res.lifted, res.error)) return res;

        // Stage 4.
        emit::EmitOptions eopts;
        eopts.out_dir = opts.out_dir;
        eopts.title = opts.title;
        res.emitted = emit::emit(image, fns, eopts);
        if (!res.emitted.ok) {
            res.error = res.emitted.error;
            return res;
        }

        // Stage 5 (Linux).
        res.linked = link::link(res.emitted, opts.target, opts.link);
        if (!res.linked.ok) {
            res.error = res.linked.error;
            return res;
        }

        // Stage 6.
        ProfileOptions popts;
        popts.binary = res.linked.binary;
        popts.trace_path = opts.out_dir / "profile" / ("round" + std::to_string(r) + ".trace.json");
        popts.stdout_capture = opts.out_dir / "profile" / ("round" + std::to_string(r) + ".stdout");
        popts.timeout_seconds = opts.timeout_seconds;
        popts.frames = opts.profile_frames;
        popts.extra_args = opts.profile_args;
        // Memory cards: a fresh empty folder per round under the build's output (never beside a
        // packaged binary, never in the caller's tree), unless the caller passed --mc-dir.
        if (std::find(popts.extra_args.begin(), popts.extra_args.end(), "--mc-dir") == popts.extra_args.end()) {
            const fs::path mc = opts.out_dir / "profile" / ("round" + std::to_string(r) + ".memcard");
            std::error_code mc_ec;
            fs::remove_all(mc, mc_ec);
            popts.extra_args.push_back("--mc-dir");
            popts.extra_args.push_back(slashes(fs::absolute(mc, mc_ec)));
        }
        res.prof = profile(popts);
        if (!res.prof.ok) {
            res.error = res.prof.error;
            return res;
        }
        if (res.prof.exit_code != 0 && !opts.allow_guest_failure) {
            res.error = "profile round " + std::to_string(r) + ": " + slashes(res.linked.binary) + " exited " +
                        std::to_string(res.prof.exit_code) + " (stderr in " + slashes(popts.stdout_capture.string() + ".err") +
                        ")";
            return res;
        }
        res.last_stdout = popts.stdout_capture;
        res.last_trace_path = popts.trace_path;
        res.rounds_run = r;
        RoundStats st;
        st.round = r;
        st.functions = res.inv.functions.size();
        st.lifted = res.lifted;
        st.coverage = res.prof.coverage;
        st.new_entries = new_entries(res.inv, res.prof.trace);
        st.exit_code = res.prof.exit_code;
        st.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        res.rounds.push_back(st);
        if (log) {
            std::fprintf(log, "round %d: functions=%zu lifted=%zu coverage=%.2f%% new_entries=%zu seconds=%.1f\n", r,
                         st.functions, st.lifted, st.coverage * 100.0, st.new_entries, st.seconds);
        }
        if (opts.no_translate) break;

        // Feed the trace back. A fixed point is a trace that teaches discover nothing.
        res.final_inv = discover(image, &res.inv, &res.prof.trace);
        have_merged = true;
        res.fixed_point = inventory_diff(res.inv, res.final_inv).empty();
        if (res.fixed_point) break;
        if (res.prof.coverage >= 0.999 && st.new_entries == 0) break;
        prior = res.final_inv;
        have_prior = true;
        last_trace = res.prof.trace;
        have_trace = true;
    }
    if (!have_merged) res.final_inv = res.inv;
    res.ok = true;
    return res;
}

}  // namespace recomp::profile
