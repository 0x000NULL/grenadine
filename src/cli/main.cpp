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
#include "profile/profile.h"
#include "recomp/trace.h"
#include "verify/autotests.h"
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
// [--no-package]`: the whole pipeline.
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

/// Interpreter entries of `trace` that are not already a block start of some function in
/// `inv`: the code the profile round found that the inventory did not know.
size_t new_entries(const recomp::Inventory& inv, const recomp::rt::Trace& trace) {
    size_t n = 0;
    for (const recomp::u32 pc : trace.interp_entries) {
        bool known = false;
        for (const recomp::Function& f : inv.functions) {
            if (pc < f.entry || pc >= f.end) continue;
            known = std::binary_search(f.blocks.begin(), f.blocks.end(), pc);
            break;
        }
        if (!known) ++n;
    }
    return n;
}

/// Lifts every function of `inv` (none with --no-translate); non-liftable ones are skipped with
/// a note (they run in the interpreter) unless `strict`, which returns false.
bool lift_all(const recomp::Image& image, const recomp::Inventory& inv, bool no_translate, bool strict,
              std::vector<recomp::ir::IrFunction>& fns, size_t& lifted) {
    fns.clear();
    lifted = 0;
    if (no_translate) return true;
    recomp::ir::LiftOptions lopts;
    lopts.strict = strict;
    for (const recomp::Function& f : inv.functions) {
        recomp::ir::LiftInput in;
        in.entry = f.entry;
        in.end = f.end;
        in.name = f.name;
        in.blocks = f.blocks;
        recomp::ir::IrFunction fn = recomp::r5900::lift(image, in, lopts);
        if (!fn.liftable) {
            if (strict) {
                std::fprintf(stderr, "recomp: %s @0x%08x is not liftable: %s\n", f.name.c_str(), f.entry, fn.reason.c_str());
                return false;
            }
            std::fprintf(stderr, "lift: skipping %s @0x%08x (%s); it runs in the interpreter\n", f.name.c_str(), f.entry,
                         fn.reason.c_str());
            continue;
        }
        ++lifted;
        fns.push_back(std::move(fn));
    }
    return true;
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
    bool no_translate = false;
    bool no_package = false;
    bool strict = false;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--platform") == 0 && has_value) platform = argv[++i];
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
                     "                    [--expect <file>] [--dist <dir>] [--no-package]\n"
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

    // Stages 2-6, to a fixed point.
    recomp::Inventory inv;              // what the current round built from
    recomp::Inventory merged;           // inv + the current round's trace
    bool have_merged = false;
    recomp::rt::Trace last_trace;
    bool have_trace = false;
    std::vector<recomp::ir::IrFunction> fns;
    size_t lifted = 0;
    recomp::emit::EmitResult emitted;
    recomp::link::LinkResult linked_linux;
    recomp::profile::ProfileResult prof;
    fs::path last_stdout;
    fs::path last_trace_path;
    int rounds_run = 0;
    bool fixed_point = false;
    for (int r = 1; r <= rounds; ++r) {
        // Stage 2.
        inv = recomp::discover(image, have_prior ? &prior : nullptr, have_trace ? &last_trace : nullptr);
        std::fprintf(stderr, "discover: %s\n", recomp::discover_summary(inv).c_str());

        // Stage 3.
        if (!lift_all(image, inv, no_translate, strict, fns, lifted)) return 1;

        // Stage 4.
        recomp::emit::EmitOptions eopts;
        eopts.out_dir = out_dir;
        eopts.title = title;
        emitted = recomp::emit::emit(image, fns, eopts);
        if (!emitted.ok) {
            std::fprintf(stderr, "recomp: %s\n", emitted.error.c_str());
            return 1;
        }

        // Stage 5 (Linux, for profiling; it is also the deliverable for --target x86_64-linux).
        lopts.build_dir = build_dir_for(linux_target, true);
        linked_linux = recomp::link::link(emitted, linux_target, lopts);
        if (!linked_linux.ok) {
            std::fprintf(stderr, "recomp: %s\n", linked_linux.error.c_str());
            return 1;
        }

        // Stage 6.
        recomp::profile::ProfileOptions popts;
        popts.binary = linked_linux.binary;
        popts.trace_path = out_dir / "profile" / ("round" + std::to_string(r) + ".trace.json");
        popts.stdout_capture = out_dir / "profile" / ("round" + std::to_string(r) + ".stdout");
        prof = recomp::profile::profile(popts);
        if (!prof.ok) {
            std::fprintf(stderr, "recomp: %s\n", prof.error.c_str());
            return 1;
        }
        if (prof.exit_code != 0) {
            std::fprintf(stderr, "recomp: profile round %d: %s exited %d (stderr in %s)\n", r,
                         slashes(linked_linux.binary).c_str(), prof.exit_code, slashes(popts.stdout_capture.string() + ".err").c_str());
            return 1;
        }
        last_stdout = popts.stdout_capture;
        last_trace_path = popts.trace_path;
        rounds_run = r;
        const size_t fresh = new_entries(inv, prof.trace);
        std::fprintf(stderr, "round %d: functions=%zu lifted=%zu coverage=%.2f%% new_entries=%zu\n", r, inv.functions.size(),
                     lifted, prof.coverage * 100.0, fresh);
        if (no_translate) break;

        // Feed the trace back. A fixed point is a trace that teaches discover nothing.
        merged = recomp::discover(image, &inv, &prof.trace);
        have_merged = true;
        fixed_point = recomp::inventory_diff(inv, merged).empty();
        if (fixed_point) break;
        if (prof.coverage >= 0.999 && fresh == 0) break;
        prior = merged;
        have_prior = true;
        last_trace = prof.trace;
        have_trace = true;
    }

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
    const recomp::Inventory& final_inv = have_merged ? merged : inv;
    if (!recomp::inventory_save(final_inv, inventory_path)) {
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
// [--timeout S]`: the ps2autotests conformance runner (src/verify/autotests.h). Every
// <dir>/<group>/<name>.elf with a sibling .expected is built in each mode (stages 1-5, in this
// process; --jobs caps ninja, default 3), run headless under a --timeout (default 60 s) and its
// stdout compared with the .expected byte for byte. Writes <out>/autotests.json and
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
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--autotests") == 0 && has_value) dir_arg = argv[++i];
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
    if (bad || dir_arg.empty() || jobs < 1 || timeout < 1) {
        std::fprintf(stderr,
                     "usage: recomp verify --autotests <dir> [--mode interp|translated|both] [--out <dir>] [--jobs N]\n"
                     "                     [--timeout seconds]\n");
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
    const std::vector<at::Result> results = at::run_all(opts, at::pipeline_builder(root, jobs), stderr);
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

// `recomp verify <binary> [--expect <file>] [--work <dir>]`: stage 7 on an already built binary.
// Runs it once headless and compares stdout with --expect (when given), then checks determinism
// (two runs, identical stdout and trace.json). Exit 0 iff every check passes. --work defaults to
// <binary>.verify/ next to the binary.
int cmd_verify(int argc, char** argv) {
    using namespace build_detail;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--autotests") == 0) return cmd_verify_autotests(argc, argv);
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
                 "                    [--dist <dir>] [--no-package]\n"
                 "       recomp verify <binary> [--expect <file>] [--work <dir>]\n"
                 "       recomp verify --autotests <dir> [--mode interp|translated|both] [--out <dir>] [--jobs N]\n"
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
