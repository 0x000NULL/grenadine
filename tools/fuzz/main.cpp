// recomp_fuzz: see fuzz.h. Usage:
//
//   recomp_fuzz --seed S --batches B --per-batch N --out <dir> [--jobs J] [--no-minimize] [--keep]
//               [--index I] [--start-batch K]   (K: resume at batch K of the same seed; exact)
//   recomp_fuzz --replay <case dir> --out <dir> [--jobs J] [--verbose] [--rewrite]
//
// Fuzz mode generates B batches of N cases from seed S (case (S, b, i) is reproducible on its
// own), and for every mismatch prints the case's origin, its lifted disassembly and the first
// differing fields, minimizes it and writes <out>/cases/<name>.case (copy it into
// tests/unit/fuzz_regress/ to keep it as a regression). Replay mode runs every *.case file of a
// directory (--rewrite also writes each to <out>/cases/ with its disassembly header regenerated,
// e.g. for a hand-written case). Both print FUZZ_OK and exit 0 when nothing differed; exit 1 on a difference, 2 on a
// harness failure (e.g. a case the lifter refuses: a generator bug), 3 on a hang.
//
// The interpreter's own stderr lines (every case ends in BREAK, which it logs) and any sanitizer
// report go to <out>/stderr.log, rewritten per batch; the fuzzer's report goes to the original
// stderr.
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>

#include "fuzz.h"
#include "lift/r5900/decode.h"
#include "link/link.h"

namespace fs = std::filesystem;
using namespace recomp;
using namespace recomp::fuzz;

namespace {

void usage() {
    std::fprintf(stderr,
                 "usage: recomp_fuzz --seed S --batches B --per-batch N --out <dir> [--jobs J] [--no-minimize] "
                 "[--keep] [--index I]\n"
                 "       recomp_fuzz --replay <case dir> --out <dir> [--jobs J] [--keep] [--verbose] [--rewrite]\n");
}

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// Points fd 2 at <out>/stderr.log (truncated): the interpreter logs every BREAK it executes.
void redirect_stderr(const fs::path& out) {
    std::fflush(stderr);
    const int fd = open((out / "stderr.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        dup2(fd, 2);
        close(fd);
    }
}

// ------------------------------------------------------------------------------ minimizer
/// Candidate simplifications of `items` (the terminator, the last item, is kept), most
/// aggressive first: remove chunks of top-level items (halving sizes), remove loop-body items,
/// then simplify single items (slot -> nop, branch -> its slot, loop -> its body, 1 iteration).
std::vector<std::vector<Item>> candidates(const std::vector<Item>& items) {
    std::vector<std::vector<Item>> out;
    const std::size_t n = items.size() - 1;
    for (std::size_t len = n; len >= 1; len /= 2) {
        for (std::size_t start = 0; start < n; start += len) {
            std::vector<Item> c;
            for (std::size_t k = 0; k < items.size(); ++k) {
                if (k >= start && k < start + len && k < n) continue;
                c.push_back(items[k]);
            }
            out.push_back(std::move(c));
        }
        if (len == 1) break;
    }
    // Per-item simplifications, applied to a container and a position inside it.
    auto simplify = [&](const std::function<std::vector<Item>*(std::vector<Item>&)>& container, std::size_t k,
                        const Item& it) {
        auto emit = [&](const std::function<void(std::vector<Item>&)>& edit) {
            std::vector<Item> c = items;
            edit(*container(c));
            out.push_back(std::move(c));
        };
        if ((it.kind == ItemKind::Branch || it.kind == ItemKind::JumpReg || it.kind == ItemKind::Loop) &&
            (it.slot != 0 || !it.pre.empty())) {
            emit([k](std::vector<Item>& v) {
                v[k].slot = 0;
                if (v[k].kind != ItemKind::Loop) v[k].pre.clear();
            });
        }
        if (it.kind == ItemKind::Branch || it.kind == ItemKind::JumpReg) {
            emit([k](std::vector<Item>& v) {
                Item s = v[k];
                const int ord = s.ord;
                if (s.slot == 0) {
                    v.erase(v.begin() + static_cast<std::ptrdiff_t>(k));
                    return;
                }
                Item r;
                r.ord = ord;
                r.kind = s.pre.empty() ? ItemKind::Plain : ItemKind::Mem;
                r.pre = s.pre;
                r.word = s.slot;
                v[k] = r;
            });
        }
        if (it.kind == ItemKind::Loop) {
            emit([k](std::vector<Item>& v) {
                std::vector<Item> body = v[k].body;
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(k));
                v.insert(v.begin() + static_cast<std::ptrdiff_t>(k), body.begin(), body.end());
            });
            if (it.iters > 1) emit([k](std::vector<Item>& v) { v[k].iters = 1; });
        }
    };
    for (std::size_t k = 0; k < n; ++k) {
        const Item& it = items[k];
        if (it.kind != ItemKind::Loop) continue;
        for (std::size_t j = 0; j < it.body.size(); ++j) {
            std::vector<Item> c = items;
            c[k].body.erase(c[k].body.begin() + static_cast<std::ptrdiff_t>(j));
            out.push_back(std::move(c));
        }
    }
    for (std::size_t k = 0; k < n; ++k) {
        simplify([](std::vector<Item>& v) { return &v; }, k, items[k]);
        if (items[k].kind == ItemKind::Loop) {
            for (std::size_t j = 0; j < items[k].body.size(); ++j) {
                simplify([k](std::vector<Item>& v) { return &v[k].body; }, j, items[k].body[j]);
            }
        }
    }
    // Loop bodies renumbered by the edits above keep their ords; targets stay valid (a target
    // names an ord, resolved to the next surviving item).
    return out;
}

struct Minimized {
    Case c;
    std::unique_ptr<State> state;
    std::string diff;
    std::string disasm;
};

/// Delta-debugs `failing` while it still mismatches on the same field class: one compiled batch
/// per round holding every candidate, then the state is simplified (no recompile needed).
bool minimize(const Options& opts, const Case& failing, const std::string& cls, Minimized& m) {
    Case cur = failing;
    auto st = new_state();
    case_state(failing, *st);
    for (int round = 0; round < 200; ++round) {
        std::vector<std::vector<Item>> cands = candidates(cur.items);
        if (cands.empty()) break;
        if (cands.size() > 600) cands.resize(600);
        std::vector<Case> batch_cases;
        for (auto& items : cands) {
            Case c = cur;
            c.items = std::move(items);
            batch_cases.push_back(std::move(c));
        }
        Batch b(opts, "minimize");
        if (!b.build(batch_cases)) {
            std::fprintf(opts.report, "recomp_fuzz: minimize round %d: %s\n", round, b.error().c_str());
            return false;
        }
        bool found = false;
        for (std::size_t i = 0; i < batch_cases.size(); ++i) {
            const Outcome o = b.run(i, *st);
            if (!o.equal && o.field_class == cls) {
                cur.items = batch_cases[i].items;
                found = true;
                break;
            }
        }
        if (!found) break;
    }
    // State: zero what does not matter, one field (group) at a time.
    std::vector<Case> one{cur};
    Batch b(opts, "minimize");
    if (!b.build(one)) {
        std::fprintf(opts.report, "recomp_fuzz: minimize: %s\n", b.error().c_str());
        return false;
    }
    auto still = [&](const State& s) {
        const Outcome o = b.run(0, s);
        return !o.equal && o.field_class == cls;
    };
    if (!still(*st)) {
        std::fprintf(opts.report, "recomp_fuzz: minimize: the minimized case no longer reproduces\n");
        return false;
    }
    std::vector<std::function<void(State&)>> edits;
    edits.push_back([](State& s) { std::memset(s.win, 0, sizeof s.win); });
    edits.push_back([](State& s) { std::memset(s.spr, 0, sizeof s.spr); });
    edits.push_back([](State& s) { std::memset(s.ctx.vu0_mem, 0, sizeof s.ctx.vu0_mem); });
    edits.push_back([](State& s) { std::memset(s.ctx.vu0_micro, 0, sizeof s.ctx.vu0_micro); });
    for (int i = 1; i < 32; ++i) {
        edits.push_back([i](State& s) { s.ctx.gpr[i] = u128{}; });
        edits.push_back([i](State& s) { s.ctx.gpr[i].d[1] = 0; });
    }
    edits.push_back([](State& s) { s.ctx.hi = u128{}; });
    edits.push_back([](State& s) { s.ctx.lo = u128{}; });
    edits.push_back([](State& s) { s.ctx.hi.d[1] = 0; });
    edits.push_back([](State& s) { s.ctx.lo.d[1] = 0; });
    for (int i = 0; i < 32; ++i) edits.push_back([i](State& s) { s.ctx.fpr[i] = 0; });
    for (int i = 1; i < 32; ++i) edits.push_back([i](State& s) { s.ctx.vf[i] = u128{}; });
    for (int i = 0; i < 32; ++i) edits.push_back([i](State& s) { s.ctx.vi[i] = 0; });
    for (int i = 0; i < 32; ++i) edits.push_back([i](State& s) { s.ctx.cop0_regs[i] = 0; });
    edits.push_back([](State& s) { s.ctx.vacc = u128{}; });
    edits.push_back([](State& s) { s.ctx.fcr31 = 0; });
    edits.push_back([](State& s) { s.ctx.acc = 0; });
    edits.push_back([](State& s) { s.ctx.sa = 0; });
    edits.push_back([](State& s) { s.ctx.cycles = 0; s.ctx.cop0_perf_sync = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_perf_sync = s.ctx.cycles; });
    edits.push_back([](State& s) { s.ctx.cop0_status = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_cause = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_epc = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_count_bias = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_pccr = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_pcr0 = 0; });
    edits.push_back([](State& s) { s.ctx.cop0_pcr1 = 0; });
    auto trial = new_state();
    for (const auto& e : edits) {
        std::memcpy(static_cast<void*>(trial.get()), st.get(), sizeof(State));
        e(*trial);
        if (still(*trial)) std::memcpy(static_cast<void*>(st.get()), trial.get(), sizeof(State));
    }
    const Outcome o = b.run(0, *st);
    m.c = cur;
    m.state = std::move(st);
    m.diff = o.diff;
    // Disassembly at the canonical address (slot 0), as in the case file header.
    m.disasm = b.disasm(0);
    return true;
}

std::string sanitize(const std::string& s) {
    std::string o;
    for (char ch : s) o += (std::isalnum(static_cast<unsigned char>(ch)) ? ch : '_');
    return o;
}

bool write_case(const Options& opts, const Minimized& m, const std::string& name, const std::string& comment) {
    std::error_code ec;
    fs::create_directories(opts.out / "cases", ec);
    const fs::path p = opts.out / "cases" / (name + ".case");
    std::ofstream f(p, std::ios::binary);
    f << case_to_text(m.c, *m.state, comment, m.disasm);
    if (!f) return false;
    std::fprintf(opts.report, "recomp_fuzz: minimized case written to %s\n", p.string().c_str());
    return true;
}

void report_mismatch(const Options& opts, const Case& c, const Batch& b, std::size_t i, const Outcome& o) {
    std::fprintf(opts.report,
                 "recomp_fuzz: MISMATCH %s (translated exit %d, interpreter exit %d)\n%s--- lifted case ---\n%s",
                 c.origin.c_str(), o.exit_translated, o.exit_interp, o.diff.c_str(), b.disasm(i).c_str());
}

// ------------------------------------------------------------------------------------ modes
int replay(const Options& opts, const fs::path& dir, bool rewrite) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() == ".case") files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::fprintf(opts.report, "recomp_fuzz: no .case files in %s\n", dir.string().c_str());
        return 2;
    }
    std::vector<Case> cases;
    for (const fs::path& p : files) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        Case c;
        std::string err;
        if (!case_from_text(ss.str(), c, err)) {
            std::fprintf(opts.report, "recomp_fuzz: %s: %s\n", p.string().c_str(), err.c_str());
            return 2;
        }
        if (c.origin.empty()) c.origin = p.filename().string();
        cases.push_back(std::move(c));
    }
    redirect_stderr(opts.out);
    Batch b(opts, "replay");
    if (!b.build(cases)) {
        std::fprintf(opts.report, "recomp_fuzz: replay: %s\n", b.error().c_str());
        return 2;
    }
    int diffs = b.warnings();  // a compiler warning in generated code fails the replay too
    auto st = new_state();
    for (std::size_t i = 0; i < cases.size(); ++i) {
        case_state(cases[i], *st);
        const Outcome o = b.run(i, *st);
        if (!o.equal) {
            ++diffs;
            std::fprintf(opts.report, "recomp_fuzz: %s:\n", files[i].string().c_str());
            report_mismatch(opts, cases[i], b, i, o);
        } else if (opts.verbose) {
            std::fprintf(opts.report, "recomp_fuzz: %s ok (%s)\n", files[i].filename().string().c_str(),
                         cases[i].origin.c_str());
        }
        if (rewrite) {
            // Same code and state; the header (disassembly at 0x00100000) is regenerated.
            std::vector<Case> one{cases[i]};
            Batch sb(opts, "rewrite");
            if (!sb.build(one)) {
                std::fprintf(opts.report, "recomp_fuzz: rewrite %s: %s\n", files[i].string().c_str(), sb.error().c_str());
                return 2;
            }
            std::error_code wec;
            fs::create_directories(opts.out / "cases", wec);
            std::ofstream f(opts.out / "cases" / files[i].filename(), std::ios::binary);
            f << case_to_text(cases[i], *st, cases[i].note, sb.disasm(0));
        }
    }
    const std::string ram = b.ram_check();
    if (!ram.empty()) {
        ++diffs;
        std::fprintf(opts.report, "recomp_fuzz: %s\n", ram.c_str());
    }
    std::printf("recomp_fuzz: replay %zu cases from %s, %d diffs\n", cases.size(), dir.string().c_str(), diffs);
    if (diffs == 0) std::printf("FUZZ_OK\n");
    return diffs ? 1 : 0;
}

int run_fuzz(const Options& opts, u64 seed, u64 start_batch, u64 batches, u64 per_batch, bool do_minimize,
             long only_index) {
    const double t0 = now_s();
    u64 total = 0, diffs = 0, cyc_translated = 0, cyc_total = 0, words = 0;
    double t_compile = 0, t_run = 0;
    std::vector<u64> hist;
    auto st = new_state();
    constexpr int kMaxMinimize = 8;
    int minimized = 0;
    std::map<std::string, int> minimized_by_class;
    for (u64 bi = start_batch; bi < batches; ++bi) {
        redirect_stderr(opts.out);
        std::vector<Case> cases;
        if (only_index >= 0) {
            cases.push_back(generate(seed, bi, static_cast<u64>(only_index)));
        } else {
            for (u64 i = 0; i < per_batch; ++i) cases.push_back(generate(seed, bi, i));
        }
        Batch b(opts, "batch");
        if (!b.build(cases)) {
            std::fprintf(opts.report, "recomp_fuzz: batch %" PRIu64 ": %s\n", bi, b.error().c_str());
            return 2;
        }
        t_compile += b.compile_seconds();
        diffs += static_cast<u64>(b.warnings());
        const double tr = now_s();
        u64 batch_diffs = 0;
        for (std::size_t i = 0; i < cases.size(); ++i) {
            case_state(cases[i], *st);
            const Outcome o = b.run(i, *st);
            ++total;
            words += cases[i].words.size();
            count_ops(cases[i].words, hist);
            cyc_translated += o.cycles_translated;
            cyc_total += o.cycles_total;
            if (opts.verbose && only_index >= 0) {
                std::fprintf(opts.report, "%s--- state ---\n%s", b.disasm(i).c_str(), state_to_text(*st).c_str());
            }
            if (o.equal) continue;
            ++diffs;
            ++batch_diffs;
            report_mismatch(opts, cases[i], b, i, o);
            // Minimizing costs a few compiles; a systematic bug would hit many cases, so at most
            // kMaxMinimize per run and two per first-differing field class.
            int& per_class = minimized_by_class[o.field_class];
            if (do_minimize && minimized < kMaxMinimize && per_class < 2) {
                ++minimized;
                ++per_class;
                Minimized m;
                if (minimize(opts, cases[i], o.field_class, m)) {
                    std::fprintf(opts.report, "recomp_fuzz: minimized:\n%s%s", m.disasm.c_str(), m.diff.c_str());
                    write_case(opts, m, sanitize(cases[i].origin),
                               "first difference (minimized):\n" + m.diff);
                }
            }
        }
        const std::string ram = b.ram_check();
        if (!ram.empty()) {
            ++diffs;
            ++batch_diffs;
            std::fprintf(opts.report, "recomp_fuzz: batch %" PRIu64 ": %s\n", bi, ram.c_str());
        }
        t_run += now_s() - tr;
        std::fprintf(opts.report,
                     "recomp_fuzz: batch %" PRIu64 "/%" PRIu64 ": %zu cases, %" PRIu64 " diffs, compile %.1f s, run %.2f s\n",
                     bi + 1, batches, cases.size(), batch_diffs, b.compile_seconds(), now_s() - tr);
        std::fflush(opts.report);
    }
    const double secs = now_s() - t0;
    u32 covered = 0;
    for (u64 h : hist) covered += h ? 1u : 0u;
    std::printf("recomp_fuzz: seed %" PRIu64 " batches %" PRIu64 " per-batch %" PRIu64 ": %" PRIu64
                " sequences (%" PRIu64 " instructions, %u distinct ops of %u), %" PRIu64
                " diffs, %.1f s (compile %.1f s, run %.1f s), %.1f sequences/s, translated cycles %.1f%%\n",
                seed, batches, per_batch, total, words, covered, pool_op_count(), diffs, secs, t_compile, t_run,
                secs > 0 ? static_cast<double>(total) / secs : 0.0,
                cyc_total ? 100.0 * static_cast<double>(cyc_translated) / static_cast<double>(cyc_total) : 0.0);
    if (diffs == 0) std::printf("FUZZ_OK\n");
    return diffs ? 1 : 0;
}

bool parse_u64(const char* s, u64& v) {
    char* end = nullptr;
    v = std::strtoull(s, &end, 0);
    return end && *end == 0 && *s;
}

}  // namespace

int main(int argc, char** argv) {
    Options opts;
    u64 seed = 1, start_batch = 0, batches = 1, per_batch = 500;
    long only_index = -1;
    bool do_minimize = true;
    fs::path replay_dir;
    bool rewrite = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        u64 v = 0;
        if (a == "--seed" && parse_u64(val(), v)) seed = v;
        else if (a == "--batches" && parse_u64(val(), v)) batches = v;
        else if (a == "--start-batch" && parse_u64(val(), v)) start_batch = v;
        else if (a == "--per-batch" && parse_u64(val(), v)) per_batch = v;
        else if (a == "--jobs" && parse_u64(val(), v)) opts.jobs = static_cast<int>(std::clamp<u64>(v, 1, 3));
        else if (a == "--index" && parse_u64(val(), v)) only_index = static_cast<long>(v);
        else if (a == "--out") opts.out = val();
        else if (a == "--replay") replay_dir = val();
        else if (a == "--no-minimize") do_minimize = false;
        else if (a == "--rewrite") rewrite = true;
        else if (a == "--keep") opts.keep = true;
        else if (a == "--verbose") opts.verbose = true;
        else {
            usage();
            return 2;
        }
    }
    if (opts.out.empty() || per_batch == 0 || per_batch > kMaxBatch) {
        usage();
        return 2;
    }
    opts.root = link::find_recomp_root();
    if (opts.root.empty()) {
        std::fprintf(stderr, "recomp_fuzz: cannot find the recomp checkout (cmake/game.cmake)\n");
        return 2;
    }
    std::error_code ec;
    fs::create_directories(opts.out, ec);
    opts.out = fs::absolute(opts.out, ec);
    // Keep a handle on the real stderr for the report; fd 2 becomes <out>/stderr.log per batch.
    const int report_fd = dup(2);
    opts.report = report_fd >= 0 ? fdopen(report_fd, "w") : stderr;
    std::setvbuf(opts.report, nullptr, _IOLBF, 0);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const int rc = replay_dir.empty() ? run_fuzz(opts, seed, start_batch, batches, per_batch, do_minimize, only_index)
                                      : replay(opts, replay_dir, rewrite);
    std::fflush(stdout);
    if (opts.report != stderr) std::fclose(opts.report);
    return rc;
}
