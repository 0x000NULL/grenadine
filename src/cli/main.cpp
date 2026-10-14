// recomp command-line driver. `recomp build` runs every stage; the per-stage subcommands exist
// so a single stage can be exercised and its artifact inspected.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "common/version.h"
#include "discover/discover.h"
#include "discover/inventory.h"
#include "emit/emit.h"
#include "ingest/ingest.h"
#include "lift/r5900/lift.h"
#include "link/link.h"
#include "package/package.h"
#include "profile/loop.h"
#include "profile/profile.h"
#include "recomp/trace.h"
#include "verify/autotests.h"
#include "verify/samples.h"
#include "verify/verify.h"

namespace {

// `recomp ingest <file>`: stage 1 alone, image JSON on stdout.
int cmd_ingest(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: recomp ingest <rom|elf>\n");
        return 2;
    }
    const recomp::IngestResult r = recomp::ingest(argv[2]);
    if (!r.ok) {
        std::fprintf(stderr, "recomp: %s\n", r.error.c_str());
        return 1;
    }
    std::fputs(recomp::image_to_json(r.image).c_str(), stdout);
    return 0;
}

// `recomp discover <elf> [--prior inv.json] [--trace trace.json] [--out inventory.json]`:
// stage 2 alone, inventory JSON on stdout, one-line summary on stderr.
int cmd_discover(int argc, char** argv) {
    const char* input = nullptr;
    const char* prior_path = nullptr;
    const char* trace_path = nullptr;
    const char* out_path = nullptr;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--prior") == 0 && has_value) prior_path = argv[++i];
        else if (std::strcmp(a, "--trace") == 0 && has_value) trace_path = argv[++i];
        else if (std::strcmp(a, "--out") == 0 && has_value) out_path = argv[++i];
        else if (a[0] == '-' || input) bad = true;
        else input = a;
    }
    if (bad || !input) {
        std::fprintf(stderr, "usage: recomp discover <rom|elf> [--prior inv.json] [--trace trace.json] [--out inventory.json]\n");
        return 2;
    }
    const recomp::IngestResult r = recomp::ingest(input);
    if (!r.ok) {
        std::fprintf(stderr, "recomp: %s\n", r.error.c_str());
        return 1;
    }
    recomp::Inventory prior;
    if (prior_path && !recomp::inventory_load(prior_path, prior)) {
        std::fprintf(stderr, "recomp: cannot read prior inventory %s\n", prior_path);
        return 1;
    }
    recomp::rt::Trace trace;
    if (trace_path && !recomp::rt::trace_load_json(trace_path, trace)) {
        std::fprintf(stderr, "recomp: cannot read trace %s\n", trace_path);
        return 1;
    }
    const recomp::Inventory inv =
        recomp::discover(r.image, prior_path ? &prior : nullptr, trace_path ? &trace : nullptr);
    if (out_path && !recomp::inventory_save(inv, out_path)) {
        std::fprintf(stderr, "recomp: cannot write %s\n", out_path);
        return 1;
    }
    std::fputs(recomp::inventory_to_json(inv).c_str(), stdout);
    std::fprintf(stderr, "discover: %s\n", recomp::discover_summary(inv).c_str());
    return 0;
}

// `recomp lift <elf> <entry-hex> [--end hex] [--strict]`: stage 3 alone, IR text on stdout. The
// end defaults to the symtab's size for a function symbol at entry; the block split is recomputed
// by the lift (no inventory needed). With --strict a non-liftable function exits 1.
int cmd_lift(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: recomp lift <elf> <entry-hex> [--end hex] [--strict]\n");
        return 2;
    }
    recomp::ir::LiftInput in;
    recomp::ir::LiftOptions opts;
    in.entry = static_cast<recomp::u32>(std::strtoul(argv[3], nullptr, 16));
    for (int i = 4; i < argc; ++i) {
        if (std::strcmp(argv[i], "--strict") == 0) {
            opts.strict = true;
        } else if (std::strcmp(argv[i], "--end") == 0 && i + 1 < argc) {
            in.end = static_cast<recomp::u32>(std::strtoul(argv[++i], nullptr, 16));
        } else {
            std::fprintf(stderr, "recomp lift: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }
    const recomp::IngestResult r = recomp::ingest(argv[2]);
    if (!r.ok) {
        std::fprintf(stderr, "recomp: %s\n", r.error.c_str());
        return 1;
    }
    in.name = "fn";
    for (const recomp::Symbol& s : r.image.symtab) {
        if (s.addr != in.entry || !s.func) continue;
        in.name = s.name;
        if (in.end == 0 && s.size != 0) in.end = s.addr + s.size;
        break;
    }
    if (in.end == 0) {
        std::fprintf(stderr, "recomp lift: no function symbol at 0x%08x, pass --end <hex>\n", in.entry);
        return 2;
    }
    const recomp::ir::IrFunction fn = recomp::r5900::lift(r.image, in, opts);
    std::fputs(recomp::r5900::ir_to_text(fn).c_str(), stdout);
    if (!fn.liftable && opts.strict) {
        std::fprintf(stderr, "recomp lift: %s\n", fn.reason.c_str());
        return 1;
    }
    return 0;
}

// `recomp build <rom|elf> --platform ps2 --target <triple> [--out out] [--rounds N]
// [--no-translate] [--strict] [--jobs N] [--build-dir <dir>] [--expect <file>] [--dist <dir>]
// [--no-package] [--profile-frames N] [--host-dir <dir>]`: the whole pipeline.
//
// Every profile run gets a frame budget (--profile-frames, default 600 = 10.01 s of guest time,
// 0 = none; M2.5): it stops cleanly at that VBLANK with its trace, so a program that never ends
// (most ps2sdk samples, every game) still yields a trace and a coverage figure. --expect compares
// the output of that budgeted run.
//
// Round r (r <= --rounds, default and cap 5): ingest once, then discover (seeded by
// <out>/<title>/inventory.json when present, plus everything earlier rounds learned) -> lift
// every function -> emit into <out>/<title>/gen -> link an x86_64-linux binary -> profile it
// headless (stage 6) -> merge its trace back into the inventory. The loop stops at a fixed point
// (the trace taught discover nothing) or when coverage is >= 99.9% with no new interpreter
// entries. Profiling always runs the Linux build: for --target x86_64-windows the .exe is
// cross-linked once from the converged emit (DECISIONS.md #10). `--no-translate` lifts nothing,
// so the binary runs 100% in the interpreter (CONTRIBUTING.md rule 5) and there is one round.
//
// Then stage 7 (`--expect <file>`: the last profile round's stdout must equal the file byte for
// byte; the build exits 1 when it does not) and stage 8 (dist/<triple>/<title>/ under --dist,
// default <recomp root>/dist; `--no-package` skips it). Artifacts under <out>/<title>/:
// inventory.json (final), trace.json (last round), build.json, profile/round<r>.*.
namespace build_detail {

namespace fs = std::filesystem;

std::string slashes(const fs::path& p) {
    std::string s = p.string();
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

bool write_text(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

/// True when `p` lies inside `base` (both made absolute and lexically normal).
bool path_within(const fs::path& p, const fs::path& base) {
    std::error_code ec;
    const fs::path a = fs::absolute(p, ec).lexically_normal();
    const fs::path b = fs::absolute(base, ec).lexically_normal();
    const fs::path rel = a.lexically_relative(b);
    if (rel.empty()) return false;
    return *rel.begin() != "..";
}

}  // namespace build_detail

int cmd_build(int argc, char** argv) {
    using namespace build_detail;
    const char* input = nullptr;
    std::string platform = "ps2";
    std::string target_triple;
    std::string out_root = "out";
    std::string build_dir_arg;
    std::string expect_arg;
    std::string dist_arg;
    int rounds = 5;
    int jobs = 3;
    std::string host_dir_arg;  // handed to every profile run (--host-dir of the game)
    int profile_frames = 600;
    bool no_translate = false;
    bool no_package = false;
    bool strict = false;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--platform") == 0 && has_value) platform = argv[++i];
        else if (std::strcmp(a, "--profile-frames") == 0 && has_value) {
            char* end = nullptr;
            const long v = std::strtol(argv[++i], &end, 10);
            if (!end || *end != '\0' || v < 0 || v > 1000000000L) bad = true;
            else profile_frames = static_cast<int>(v);
        }
        else if (std::strcmp(a, "--host-dir") == 0 && has_value) host_dir_arg = argv[++i];
        else if (std::strcmp(a, "--target") == 0 && has_value) target_triple = argv[++i];
        else if (std::strcmp(a, "--out") == 0 && has_value) out_root = argv[++i];
        else if (std::strcmp(a, "--build-dir") == 0 && has_value) build_dir_arg = argv[++i];
        else if (std::strcmp(a, "--expect") == 0 && has_value) expect_arg = argv[++i];
        else if (std::strcmp(a, "--dist") == 0 && has_value) dist_arg = argv[++i];
        else if (std::strcmp(a, "--rounds") == 0 && has_value) rounds = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--jobs") == 0 && has_value) jobs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--no-translate") == 0) no_translate = true;
        else if (std::strcmp(a, "--no-package") == 0) no_package = true;
        else if (std::strcmp(a, "--strict") == 0) strict = true;
        else if (a[0] == '-' || input) bad = true;
        else input = a;
    }
    if (bad || !input || target_triple.empty() || rounds < 1 || jobs < 1) {
        std::fprintf(stderr,
                     "usage: recomp build <rom|elf> --platform ps2 --target <triple> [--out out] [--rounds N]\n"
                     "                    [--no-translate] [--strict] [--jobs N] [--build-dir <dir>]\n"
                     "                    [--expect <file>] [--dist <dir>] [--no-package] [--profile-frames N]\n"
                     "                    [--host-dir <dir>]\n"
                     "targets:");
        for (const std::string& t : recomp::link::known_triples()) std::fprintf(stderr, " %s", t.c_str());
        std::fprintf(stderr, "\n");
        return 2;
    }
    if (platform != "ps2") {
        std::fprintf(stderr, "recomp: unsupported platform '%s' (only ps2)\n", platform.c_str());
        return 1;
    }
    const fs::path root = recomp::link::find_recomp_root();
    if (root.empty()) {
        std::fprintf(stderr, "recomp: cannot locate the recomp checkout (no cmake/game.cmake above the executable; set RECOMP_ROOT)\n");
        return 1;
    }
    recomp::link::Target target;
    if (!recomp::link::target_from_triple(target_triple, root, target)) {
        std::fprintf(stderr, "recomp: unknown target '%s' (x86_64-linux, x86_64-windows)\n", target_triple.c_str());
        return 1;
    }
    // Profiling runs the Linux build inside the container whatever the target is.
    recomp::link::Target linux_target;
    if (!recomp::link::target_from_triple("x86_64-linux", root, linux_target)) {
        std::fprintf(stderr, "recomp: no x86_64-linux target for profiling\n");
        return 1;
    }
    const bool cross = target.triple != linux_target.triple;
    // The fixed-point loop is capped at 5 rounds (PLAN.md stage 6); --no-translate has nothing
    // to converge.
    rounds = std::min(rounds, 5);
    if (no_translate) rounds = 1;

    // Stage 1.
    const recomp::IngestResult ing = recomp::ingest(input);
    if (!ing.ok) {
        std::fprintf(stderr, "recomp: %s\n", ing.error.c_str());
        return 1;
    }
    const recomp::Image& image = ing.image;
    const std::string& title = image.title;
    const fs::path out_dir = fs::path(out_root) / title;
    std::error_code ec;
    fs::create_directories(out_dir / "profile", ec);
    if (ec) {
        std::fprintf(stderr, "recomp: cannot create %s: %s\n", slashes(out_dir / "profile").c_str(), ec.message().c_str());
        return 1;
    }

    // Stage 2 is seeded by the previous build's inventory when there is one.
    const fs::path inventory_path = out_dir / "inventory.json";
    recomp::Inventory prior;
    bool have_prior = fs::is_regular_file(inventory_path, ec);
    if (have_prior && !recomp::inventory_load(inventory_path, prior)) {
        std::fprintf(stderr, "recomp: cannot read prior inventory %s\n", slashes(inventory_path).c_str());
        return 1;
    }

    // Stage 5 build directories. Object files stay on the build volume (<root>/build) unless
    // out_dir already is there (the e2e tests' case), in which case link's default
    // <out_dir>/build/<triple> is used. The Linux profiling build gets its own directory when
    // the target is Windows: the triple is part of the path in both default cases, and an
    // explicit --build-dir gets a "-profile" sibling.
    auto build_dir_for = [&](const recomp::link::Target& t, bool profiling) -> fs::path {
        if (!build_dir_arg.empty()) {
            return profiling && cross ? fs::path(build_dir_arg + "-profile") : fs::path(build_dir_arg);
        }
        if (path_within(out_dir, root / "build")) return {};
        // Keyed by the absolute output directory so two builds of the same title in different
        // --out dirs never share a CMake cache (the e2e tests build hello several ways).
        char tag[24];
        std::snprintf(tag, sizeof tag, "%016llx",
                      static_cast<unsigned long long>(std::hash<std::string>{}(out_dir.generic_string())));
        return root / "build" / "out" / (title + "-" + tag) / t.triple;
    };
    recomp::link::LinkOptions lopts;
    lopts.recomp_root = root;
    lopts.out_dir = out_dir;
    lopts.title = title;
    lopts.jobs = jobs;

    // Stages 2-6, to a fixed point (src/profile/loop.h, shared with the autotests runner).
    recomp::profile::LoopOptions loop_opts;
    loop_opts.out_dir = out_dir;
    loop_opts.title = title;
    loop_opts.rounds = rounds;
    loop_opts.no_translate = no_translate;
    loop_opts.strict = strict;
    loop_opts.target = linux_target;
    loop_opts.link = lopts;
    loop_opts.link.build_dir = build_dir_for(linux_target, true);
    loop_opts.prior = have_prior ? &prior : nullptr;
    loop_opts.profile_frames = profile_frames;
    if (!host_dir_arg.empty()) loop_opts.profile_args = {"--host-dir", host_dir_arg};
    const recomp::profile::LoopResult loop = recomp::profile::run_loop(image, loop_opts);
    if (!loop.ok) {
        std::fprintf(stderr, "recomp: %s\n", loop.error.c_str());
        return 1;
    }
    const recomp::Inventory& inv = loop.inv;
    const size_t lifted = loop.lifted;
    const recomp::emit::EmitResult& emitted = loop.emitted;
    const recomp::link::LinkResult& linked_linux = loop.linked;
    const recomp::profile::ProfileResult& prof = loop.prof;
    const fs::path& last_stdout = loop.last_stdout;
    const fs::path& last_trace_path = loop.last_trace_path;
    const int rounds_run = loop.rounds_run;
    const bool fixed_point = loop.fixed_point;

    // Stage 5 for the real target when it is not the Linux build already in hand: the .exe is
    // cross-linked once from the converged emit.
    recomp::link::LinkResult linked = linked_linux;
    if (cross) {
        lopts.build_dir = build_dir_for(target, false);
        linked = recomp::link::link(emitted, target, lopts);
        if (!linked.ok) {
            std::fprintf(stderr, "recomp: %s\n", linked.error.c_str());
            return 1;
        }
    }

    // Stage 7: the last profile round's stdout against --expect.
    std::string verify_mode = "none";
    bool verify_pass = true;
    std::string verify_detail;
    if (!expect_arg.empty()) {
        verify_mode = "stdout";
        const recomp::verify::VerifyReport rep = recomp::verify::verify_stdout(last_stdout, expect_arg);
        verify_pass = rep.pass;
        verify_detail = rep.detail;
    }

    // Artifacts: inventory.json (everything known: next build's prior), trace.json (last
    // round), build.json.
    if (!recomp::inventory_save(loop.final_inv, inventory_path)) {
        std::fprintf(stderr, "recomp: cannot write %s\n", slashes(inventory_path).c_str());
        return 1;
    }
    fs::copy_file(last_trace_path, out_dir / "trace.json", fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::fprintf(stderr, "recomp: cannot write %s: %s\n", slashes(out_dir / "trace.json").c_str(), ec.message().c_str());
        return 1;
    }
    const fs::path dist_root = dist_arg.empty() ? root / "dist" : fs::path(dist_arg);
    const fs::path dist_dir = dist_root / target.triple / title;
    const bool will_package = !no_package && verify_pass;
    char coverage_buf[32];
    std::snprintf(coverage_buf, sizeof coverage_buf, "%.6f", prof.coverage);
    std::string bj;
    bj += "{\n";
    bj += "  \"title\": \"" + json_escape(title) + "\",\n";
    bj += "  \"target\": \"" + json_escape(target.triple) + "\",\n";
    bj += "  \"rounds_run\": " + std::to_string(rounds_run) + ",\n";
    bj += std::string("  \"fixed_point\": ") + (fixed_point ? "true" : "false") + ",\n";
    bj += std::string("  \"coverage\": ") + coverage_buf + ",\n";
    // Coverage after each profile round, in order (the last one is "coverage").
    bj += "  \"round_coverage\": [";
    for (size_t i = 0; i < loop.rounds.size(); ++i) {
        char rb[32];
        std::snprintf(rb, sizeof rb, "%s%.6f", i ? ", " : "", loop.rounds[i].coverage);
        bj += rb;
    }
    bj += "],\n";
    bj += "  \"cycles_total\": " + std::to_string(prof.trace.cycles_total) + ",\n";
    bj += "  \"cycles_translated\": " + std::to_string(prof.trace.cycles_translated) + ",\n";
    bj += "  \"functions_total\": " + std::to_string(inv.functions.size()) + ",\n";
    bj += "  \"functions_lifted\": " + std::to_string(lifted) + ",\n";
    bj += "  \"tus\": " + std::to_string(emitted.tus.size()) + ",\n";
    bj += "  \"binary\": \"" + json_escape(slashes(linked.binary)) + "\",\n";
    bj += "  \"verify\": {\"mode\": \"" + verify_mode + "\", \"pass\": " + (verify_pass ? "true" : "false") +
          ", \"expected\": \"" + json_escape(expect_arg.empty() ? "" : slashes(expect_arg)) + "\"},\n";
    bj += "  \"package\": \"" + json_escape(will_package ? slashes(dist_dir) : "") + "\"\n";
    bj += "}\n";
    const fs::path build_json = out_dir / "build.json";
    if (!write_text(build_json, bj)) {
        std::fprintf(stderr, "recomp: cannot write %s\n", slashes(build_json).c_str());
        return 1;
    }
    std::printf("build: %s %s functions=%zu lifted=%zu tus=%zu rounds=%d fixed_point=%s coverage=%.2f%% binary=%s\n",
                title.c_str(), target.triple.c_str(), inv.functions.size(), lifted, emitted.tus.size(), rounds_run,
                fixed_point ? "yes" : "no", prof.coverage * 100.0, slashes(linked.binary).c_str());
    if (verify_mode != "none") {
        std::printf("verify: stdout %s (%s)\n", verify_pass ? "pass" : "FAIL", slashes(expect_arg).c_str());
        if (!verify_pass) {
            std::fprintf(stderr, "recomp: %s\n", verify_detail.c_str());
            return 1;
        }
    }

    // Stage 8.
    if (will_package) {
        std::string perr;
        const fs::path packaged =
            recomp::package::package(linked.binary, title, target, dist_root, image, bj, &perr);
        if (packaged.empty()) {
            std::fprintf(stderr, "recomp: %s\n", perr.c_str());
            return 1;
        }
        std::printf("package: %s\n", slashes(packaged).c_str());
    }
    return 0;
}

// `recomp verify --autotests <dir> [--mode interp|translated|both] [--out <dir>] [--jobs N]
// [--timeout S] [--rounds N]`: the ps2autotests conformance runner (src/verify/autotests.h).
// Every <dir>/<group>/<name>.elf with a sibling .expected is built in each mode (in this
// process; --jobs caps ninja, default 3; translated mode runs the profile loop of `recomp build`
// for up to --rounds rounds, default 5, cap 5), run headless under a --timeout (default 60 s) and
// its stdout compared with the .expected byte for byte. Writes <out>/autotests.json and
// <out>/autotests.md (--out defaults to out/autotests), prints the markdown table and the
// summary line `autotests: interp P/N translated P/N` on stdout, progress on stderr. Exit 0 when
// every test was attempted (whatever passed; gating on the counts is the caller's job), 1 when
// nothing was found or a report could not be written, 2 on usage errors.
int cmd_verify_autotests(int argc, char** argv) {
    using namespace build_detail;
    namespace at = recomp::verify::autotests;
    std::string dir_arg;
    std::string mode_arg = "interp";
    std::string out_arg = "out/autotests";
    int jobs = 3;
    int timeout = 60;
    int rounds = 5;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--autotests") == 0 && has_value) dir_arg = argv[++i];
        else if (std::strcmp(a, "--rounds") == 0 && has_value) rounds = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--mode") == 0 && has_value) mode_arg = argv[++i];
        else if (std::strcmp(a, "--out") == 0 && has_value) out_arg = argv[++i];
        else if (std::strcmp(a, "--jobs") == 0 && has_value) jobs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--timeout") == 0 && has_value) timeout = std::atoi(argv[++i]);
        else bad = true;
    }
    at::Options opts;
    if (mode_arg == "interp") opts.modes = {at::Mode::Interp};
    else if (mode_arg == "translated") opts.modes = {at::Mode::Translated};
    else if (mode_arg == "both") opts.modes = {at::Mode::Interp, at::Mode::Translated};
    else bad = true;
    if (bad || dir_arg.empty() || jobs < 1 || timeout < 1 || rounds < 1) {
        std::fprintf(stderr,
                     "usage: recomp verify --autotests <dir> [--mode interp|translated|both] [--out <dir>] [--jobs N]\n"
                     "                     [--timeout seconds] [--rounds N]\n");
        return 2;
    }
    const fs::path root = recomp::link::find_recomp_root();
    if (root.empty()) {
        std::fprintf(stderr, "recomp: cannot locate the recomp checkout (no cmake/game.cmake above the executable; set RECOMP_ROOT)\n");
        return 1;
    }
    opts.dir = dir_arg;
    opts.out = out_arg;
    opts.timeout_seconds = timeout;
    if (at::find_tests(opts.dir).empty()) {
        std::fprintf(stderr, "recomp: no <group>/<name>.elf with a sibling .expected under %s\n", dir_arg.c_str());
        return 1;
    }
    const std::vector<at::Result> results =
        at::run_all(opts, at::pipeline_builder(root, jobs, std::min(rounds, 5), timeout), stderr);
    const std::string md = at::report_markdown(results);
    const fs::path json_path = opts.out / "autotests.json";
    const fs::path md_path = opts.out / "autotests.md";
    if (!write_text(json_path, at::report_json(results)) || !write_text(md_path, md)) {
        std::fprintf(stderr, "recomp: cannot write %s / %s\n", slashes(json_path).c_str(), slashes(md_path).c_str());
        return 1;
    }
    std::fputs(md.c_str(), stdout);
    std::fprintf(stderr, "autotests: reports in %s and %s\n", slashes(json_path).c_str(), slashes(md_path).c_str());
    return 0;
}

// `recomp verify --samples <dir> [--mode interp|translated|both] [--out <dir>] [--runs N] [--jobs N]
// [--timeout S] [--rounds N]`: the ps2sdk samples runner (src/verify/samples.h). Every
// <dir>/<name>.elf with a <name>.run spec is built in each mode, run --runs times (default 3)
// with --deterministic --hash-out (hash files must be byte-identical) and, when <name>.expected
// exists, its stdout compared byte for byte. Writes <out>/samples.json and <out>/samples.md
// (--out defaults to out/samples), prints the table and `samples: interp P/N translated P/N` on
// stdout, progress on stderr. Exit 0 when every sample was attempted (gating on the counts is the
// caller's job), 1 when nothing was found or a report could not be written, 2 on usage errors.
int cmd_verify_samples(int argc, char** argv) {
    using namespace build_detail;
    namespace sm = recomp::verify::samples;
    namespace at = recomp::verify::autotests;
    std::string dir_arg;
    std::string mode_arg = "interp";
    std::string out_arg = "out/samples";
    sm::Options opts;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--samples") == 0 && has_value) dir_arg = argv[++i];
        else if (std::strcmp(a, "--mode") == 0 && has_value) mode_arg = argv[++i];
        else if (std::strcmp(a, "--out") == 0 && has_value) out_arg = argv[++i];
        else if (std::strcmp(a, "--runs") == 0 && has_value) opts.runs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--jobs") == 0 && has_value) opts.jobs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--timeout") == 0 && has_value) opts.timeout_seconds = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--rounds") == 0 && has_value) opts.translated_rounds = std::atoi(argv[++i]);
        else bad = true;
    }
    if (mode_arg == "interp") opts.modes = {at::Mode::Interp};
    else if (mode_arg == "translated") opts.modes = {at::Mode::Translated};
    else if (mode_arg == "both") opts.modes = {at::Mode::Interp, at::Mode::Translated};
    else bad = true;
    if (bad || dir_arg.empty() || opts.runs < 2 || opts.jobs < 1 || opts.timeout_seconds < 1 || opts.translated_rounds < 1) {
        std::fprintf(stderr,
                     "usage: recomp verify --samples <dir> [--mode interp|translated|both] [--out <dir>] [--runs N>=2]\n"
                     "                     [--jobs N] [--timeout seconds] [--rounds N]\n");
        return 2;
    }
    const fs::path root = recomp::link::find_recomp_root();
    if (root.empty()) {
        std::fprintf(stderr, "recomp: cannot locate the recomp checkout (no cmake/game.cmake above the executable; set RECOMP_ROOT)\n");
        return 1;
    }
    opts.dir = dir_arg;
    opts.out = out_arg;
    if (sm::find_samples(opts.dir).empty()) {
        std::fprintf(stderr, "recomp: no <name>.elf with a sibling <name>.run under %s\n", dir_arg.c_str());
        return 1;
    }
    const std::vector<sm::Result> results = sm::run_all(opts, root, stderr);
    const std::string md = sm::report_markdown(results);
    const fs::path json_path = opts.out / "samples.json";
    const fs::path md_path = opts.out / "samples.md";
    if (!write_text(json_path, sm::report_json(results)) || !write_text(md_path, md)) {
        std::fprintf(stderr, "recomp: cannot write %s / %s\n", slashes(json_path).c_str(), slashes(md_path).c_str());
        return 1;
    }
    std::fputs(md.c_str(), stdout);
    std::fprintf(stderr, "samples: reports in %s and %s\n", slashes(json_path).c_str(), slashes(md_path).c_str());
    return 0;
}

// `recomp verify --determinism <binary> [--runs N] [--frames N] [--no-translate] [--host-dir <dir>]
// [--work <dir>] [--jobs N] [--timeout S]`: PLAN.md 7(d). Runs the binary N times (default 3) with
// --deterministic --hash-out (verify.h verify_determinism_hash; every run gets a fresh copy of
// --host-dir, or an empty directory) and compares the hash.json files byte for byte. Prints one line
// per run and `determinism: pass ...` or `determinism: FAIL ... first differing frame F`. Exit 0 iff
// the runs agree. --work defaults to <binary>.determinism/.
int cmd_verify_determinism(int argc, char** argv) {
    using namespace build_detail;
    recomp::verify::DeterminismOptions d;
    std::string work_arg;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--determinism") == 0 && has_value) d.binary = argv[++i];
        else if (std::strcmp(a, "--runs") == 0 && has_value) d.runs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--frames") == 0 && has_value) {
            char* end = nullptr;
            const long long v = std::strtoll(argv[++i], &end, 10);
            if (!end || *end != '\0' || v < 0) bad = true;
            else d.frames = static_cast<std::uint64_t>(v);
        }
        else if (std::strcmp(a, "--no-translate") == 0) d.no_translate = true;
        else if (std::strcmp(a, "--host-dir") == 0 && has_value) d.host_dir = argv[++i];
        else if (std::strcmp(a, "--work") == 0 && has_value) work_arg = argv[++i];
        else if (std::strcmp(a, "--jobs") == 0 && has_value) d.jobs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--timeout") == 0 && has_value) d.timeout_seconds = std::atoi(argv[++i]);
        else bad = true;
    }
    if (bad || d.binary.empty() || d.runs < 2 || d.jobs < 1 || d.timeout_seconds < 1) {
        std::fprintf(stderr,
                     "usage: recomp verify --determinism <binary> [--runs N>=2] [--frames N] [--no-translate]\n"
                     "                     [--host-dir <dir>] [--work <dir>] [--jobs N] [--timeout seconds]\n");
        return 2;
    }
    d.work_dir = work_arg.empty() ? fs::path(d.binary.string() + ".determinism") : fs::path(work_arg);
    const recomp::verify::DeterminismReport rep = recomp::verify::verify_determinism_hash(d);
    for (size_t i = 0; i < rep.exit_codes.size(); ++i) {
        std::printf("run%zu: exit %d, %s\n", i + 1, rep.exit_codes[i], i < rep.hash_paths.size() ? slashes(rep.hash_paths[i]).c_str() : "");
    }
    if (rep.pass) {
        std::printf("determinism: pass (%d runs, %llu frame records, final state sha256 %s, stdout sha256 %s)\n",
                    static_cast<int>(rep.exit_codes.size()), static_cast<unsigned long long>(rep.frame_records),
                    rep.final_state_sha256.c_str(), rep.final_stdout_sha256.c_str());
        return 0;
    }
    if (rep.first_diff_frame > 0) {
        std::printf("determinism: FAIL run%d differs from run1, first differing frame %lld\n", rep.first_diff_run,
                    rep.first_diff_frame);
    } else if (rep.first_diff_frame == 0) {
        std::printf("determinism: FAIL run%d differs from run1 in the final record only\n", rep.first_diff_run);
    } else {
        std::printf("determinism: FAIL\n");
    }
    std::fprintf(stderr, "recomp: %s\n", rep.detail.c_str());
    return 1;
}

// `recomp verify <binary> [--expect <file>] [--work <dir>]`: stage 7 on an already built binary.
// Runs it once headless and compares stdout with --expect (when given), then checks determinism
// (two runs, identical stdout and trace.json). Exit 0 iff every check passes. --work defaults to
// <binary>.verify/ next to the binary.
int cmd_verify(int argc, char** argv) {
    using namespace build_detail;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--autotests") == 0) return cmd_verify_autotests(argc, argv);
        if (std::strcmp(argv[i], "--samples") == 0) return cmd_verify_samples(argc, argv);
        if (std::strcmp(argv[i], "--determinism") == 0) return cmd_verify_determinism(argc, argv);
    }
    const char* binary = nullptr;
    std::string expect_arg;
    std::string work_arg;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--expect") == 0 && has_value) expect_arg = argv[++i];
        else if (std::strcmp(a, "--work") == 0 && has_value) work_arg = argv[++i];
        else if (a[0] == '-' || binary) bad = true;
        else binary = a;
    }
    if (bad || !binary) {
        std::fprintf(stderr, "usage: recomp verify <binary> [--expect <file>] [--work <dir>]\n");
        return 2;
    }
    const fs::path work = work_arg.empty() ? fs::path(std::string(binary) + ".verify") : fs::path(work_arg);
    bool all_pass = true;
    if (!expect_arg.empty()) {
        recomp::profile::ProfileOptions popts;
        popts.binary = binary;
        popts.trace_path = work / "expect.trace.json";
        popts.stdout_capture = work / "expect.stdout";
        const recomp::profile::ProfileResult prof = recomp::profile::profile(popts);
        if (!prof.ok) {
            std::fprintf(stderr, "recomp: %s\n", prof.error.c_str());
            return 1;
        }
        const recomp::verify::VerifyReport rep = recomp::verify::verify_stdout(popts.stdout_capture, expect_arg);
        std::printf("verify: stdout %s (exit %d, coverage %.2f%%)\n", rep.pass ? "pass" : "FAIL", prof.exit_code,
                    prof.coverage * 100.0);
        if (!rep.pass) {
            std::fprintf(stderr, "recomp: %s\n", rep.detail.c_str());
            all_pass = false;
        }
    }
    const recomp::verify::VerifyReport det = recomp::verify::verify_determinism(binary, work / "determinism");
    std::printf("verify: determinism %s\n", det.pass ? "pass" : "FAIL");
    if (!det.pass) {
        std::fprintf(stderr, "recomp: %s\n", det.detail.c_str());
        all_pass = false;
    }
    return all_pass ? 0 : 1;
}

// `recomp emit <elf> [--out <dir>]`: stages 1-4 in a row (ingest, discover, lift every
// function, emit) into <dir>/gen; the manifest on stdout, a one-line summary on stderr. The out
// directory defaults to out/<title>.
int cmd_emit(int argc, char** argv) {
    const char* input = nullptr;
    const char* out_path = nullptr;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (a[0] == '-' || input) bad = true;
        else input = a;
    }
    if (bad || !input) {
        std::fprintf(stderr, "usage: recomp emit <rom|elf> [--out <dir>]\n");
        return 2;
    }
    const recomp::IngestResult r = recomp::ingest(input);
    if (!r.ok) {
        std::fprintf(stderr, "recomp: %s\n", r.error.c_str());
        return 1;
    }
    const recomp::Inventory inv = recomp::discover(r.image, nullptr, nullptr);
    std::vector<recomp::ir::IrFunction> fns;
    for (const recomp::Function& f : inv.functions) {
        recomp::ir::LiftInput in;
        in.entry = f.entry;
        in.end = f.end;
        in.name = f.name;
        in.blocks = f.blocks;
        fns.push_back(recomp::r5900::lift(r.image, in, recomp::ir::LiftOptions{}));
    }
    recomp::emit::EmitOptions opts;
    opts.out_dir = out_path ? std::filesystem::path(out_path) : std::filesystem::path("out") / r.image.title;
    opts.title = r.image.title;
    const recomp::emit::EmitResult res = recomp::emit::emit(r.image, fns, opts);
    if (!res.ok) {
        std::fprintf(stderr, "recomp emit: %s\n", res.error.c_str());
        return 1;
    }
    const std::filesystem::path manifest = opts.out_dir / "gen" / "manifest.json";
    if (std::FILE* f = std::fopen(manifest.string().c_str(), "rb")) {
        char buf[4096];
        std::size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) std::fwrite(buf, 1, n, stdout);
        std::fclose(f);
    }
    std::fprintf(stderr, "emit: %u functions emitted, %u skipped, %u entries -> %s\n",
                 unsigned(res.tus.size() - 2), unsigned(res.skipped.size()), unsigned(res.entries.size()),
                 (opts.out_dir / "gen").string().c_str());
    return 0;
}

int usage(std::FILE* to) {
    std::fprintf(to,
                 "%s\n"
                 "usage: recomp build <rom|elf> --platform ps2 --target <triple> [--out out/]\n"
                 "                    [--rounds 5] [--no-translate] [--strict] [--expect <file>]\n"
                 "                    [--dist <dir>] [--no-package] [--profile-frames N] [--host-dir <dir>]\n"
                 "       recomp verify <binary> [--expect <file>] [--work <dir>]\n"
                 "       recomp verify --autotests <dir> [--mode interp|translated|both] [--out <dir>] [--jobs N]\n"
                 "                     [--timeout seconds] [--rounds N]\n"
                 "       recomp verify --samples <dir> [--mode interp|translated|both] [--out <dir>] [--runs N]\n"
                 "                     [--jobs N] [--timeout seconds] [--rounds N]\n"
                 "       recomp verify --determinism <binary> [--runs N] [--frames N] [--no-translate]\n"
                 "                     [--host-dir <dir>] [--work <dir>] [--jobs N] [--timeout seconds]\n"
                 "       recomp ingest|discover|lift|emit|link|profile|package ...\n"
                 "targets: x86_64-linux, x86_64-windows\n",
                 recomp::version_string());
    return to == stdout ? 0 : 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage(stderr);
    const char* cmd = argv[1];
    if (std::strcmp(cmd, "--help") == 0 || std::strcmp(cmd, "-h") == 0 || std::strcmp(cmd, "help") == 0) {
        return usage(stdout);
    }
    if (std::strcmp(cmd, "--version") == 0) {
        std::printf("%s\n", recomp::version_string());
        return 0;
    }
    if (std::strcmp(cmd, "ingest") == 0) return cmd_ingest(argc, argv);
    if (std::strcmp(cmd, "discover") == 0) return cmd_discover(argc, argv);
    if (std::strcmp(cmd, "lift") == 0) return cmd_lift(argc, argv);
    if (std::strcmp(cmd, "emit") == 0) return cmd_emit(argc, argv);
    if (std::strcmp(cmd, "build") == 0) return cmd_build(argc, argv);
    if (std::strcmp(cmd, "verify") == 0) return cmd_verify(argc, argv);
    std::fprintf(stderr, "recomp: subcommand '%s' is not implemented yet\n", cmd);
    return 2;
}
