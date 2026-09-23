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
#include "recomp/trace.h"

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
// [--no-translate] [--strict] [--jobs N] [--build-dir <dir>]`: the whole pipeline. At M0 that is
// one round: ingest -> discover (seeded by <out>/<title>/inventory.json when present) -> lift
// every function -> emit into <out>/<title>/gen -> link for the target -> inventory.json +
// build.json. `--no-translate` lifts nothing, so the binary runs 100% in the interpreter
// (CONTRIBUTING.md rule 5). Stage 6 (profile) will fill build.json's coverage and rounds later.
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
    int rounds = 1;
    int jobs = 3;
    bool no_translate = false;
    bool strict = false;
    bool bad = false;
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        const bool has_value = i + 1 < argc;
        if (std::strcmp(a, "--platform") == 0 && has_value) platform = argv[++i];
        else if (std::strcmp(a, "--target") == 0 && has_value) target_triple = argv[++i];
        else if (std::strcmp(a, "--out") == 0 && has_value) out_root = argv[++i];
        else if (std::strcmp(a, "--build-dir") == 0 && has_value) build_dir_arg = argv[++i];
        else if (std::strcmp(a, "--rounds") == 0 && has_value) rounds = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--jobs") == 0 && has_value) jobs = std::atoi(argv[++i]);
        else if (std::strcmp(a, "--no-translate") == 0) no_translate = true;
        else if (std::strcmp(a, "--strict") == 0) strict = true;
        else if (a[0] == '-' || input) bad = true;
        else input = a;
    }
    if (bad || !input || target_triple.empty() || rounds < 1 || jobs < 1) {
        std::fprintf(stderr,
                     "usage: recomp build <rom|elf> --platform ps2 --target <triple> [--out out] [--rounds N]\n"
                     "                    [--no-translate] [--strict] [--jobs N] [--build-dir <dir>]\n"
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
    fs::create_directories(out_dir, ec);
    if (ec) {
        std::fprintf(stderr, "recomp: cannot create %s: %s\n", slashes(out_dir).c_str(), ec.message().c_str());
        return 1;
    }

    // Stage 2, seeded by the previous round's inventory when there is one.
    const fs::path inventory_path = out_dir / "inventory.json";
    recomp::Inventory prior;
    const bool have_prior = fs::is_regular_file(inventory_path, ec);
    if (have_prior && !recomp::inventory_load(inventory_path, prior)) {
        std::fprintf(stderr, "recomp: cannot read prior inventory %s\n", slashes(inventory_path).c_str());
        return 1;
    }
    const recomp::Inventory inv = recomp::discover(image, have_prior ? &prior : nullptr, nullptr);
    std::fprintf(stderr, "discover: %s\n", recomp::discover_summary(inv).c_str());

    // Stage 3: every discovered function, unless --no-translate.
    std::vector<recomp::ir::IrFunction> fns;
    size_t lifted = 0;
    if (!no_translate) {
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
                    return 1;
                }
                std::fprintf(stderr, "lift: skipping %s @0x%08x (%s); it runs in the interpreter\n", f.name.c_str(),
                             f.entry, fn.reason.c_str());
                continue;
            }
            ++lifted;
            fns.push_back(std::move(fn));
        }
    }

    // Stage 4.
    recomp::emit::EmitOptions eopts;
    eopts.out_dir = out_dir;
    eopts.title = title;
    const recomp::emit::EmitResult emitted = recomp::emit::emit(image, fns, eopts);
    if (!emitted.ok) {
        std::fprintf(stderr, "recomp: %s\n", emitted.error.c_str());
        return 1;
    }

    // Stage 5. Object files stay on the build volume (<root>/build) unless out_dir already is
    // there (the e2e test's case), in which case link's default <out_dir>/build/<triple> is used.
    recomp::link::LinkOptions lopts;
    lopts.recomp_root = root;
    lopts.out_dir = out_dir;
    lopts.title = title;
    lopts.jobs = jobs;
    if (!build_dir_arg.empty()) lopts.build_dir = build_dir_arg;
    else if (!path_within(out_dir, root / "build")) {
        // Object files stay on the (fast, named-volume) build tree, keyed by the absolute output
        // directory so two builds of the same title in different --out dirs never share a CMake
        // cache (the e2e tests build hello twice, translated and --no-translate).
        char tag[24];
        std::snprintf(tag, sizeof tag, "%016llx",
                      static_cast<unsigned long long>(std::hash<std::string>{}(out_dir.generic_string())));
        lopts.build_dir = root / "build" / "out" / (title + "-" + tag) / target.triple;
    }
    const recomp::link::LinkResult linked = recomp::link::link(emitted, target, lopts);
    if (!linked.ok) {
        std::fprintf(stderr, "recomp: %s\n", linked.error.c_str());
        return 1;
    }

    // Artifacts: inventory.json (next round's prior) and build.json.
    if (!recomp::inventory_save(inv, inventory_path)) {
        std::fprintf(stderr, "recomp: cannot write %s\n", slashes(inventory_path).c_str());
        return 1;
    }
    std::string bj;
    bj += "{\n";
    bj += "  \"title\": \"" + json_escape(title) + "\",\n";
    bj += "  \"target\": \"" + json_escape(target.triple) + "\",\n";
    bj += "  \"functions_total\": " + std::to_string(inv.functions.size()) + ",\n";
    bj += "  \"functions_lifted\": " + std::to_string(lifted) + ",\n";
    bj += "  \"tus\": " + std::to_string(emitted.tus.size()) + ",\n";
    bj += "  \"binary\": \"" + json_escape(slashes(linked.binary)) + "\",\n";
    bj += "  \"rounds\": 1,\n";
    bj += "  \"coverage\": null\n";
    bj += "}\n";
    const fs::path build_json = out_dir / "build.json";
    if (!write_text(build_json, bj)) {
        std::fprintf(stderr, "recomp: cannot write %s\n", slashes(build_json).c_str());
        return 1;
    }
    std::printf("build: %s %s functions=%zu lifted=%zu tus=%zu binary=%s\n", title.c_str(), target.triple.c_str(),
                inv.functions.size(), lifted, emitted.tus.size(), slashes(linked.binary).c_str());
    return 0;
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
                 "                    [--rounds 5] [--no-translate] [--strict]\n"
                 "       recomp ingest|discover|lift|emit|link|profile|verify|package ...\n"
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
    std::fprintf(stderr, "recomp: subcommand '%s' is not implemented yet\n", cmd);
    return 2;
}
