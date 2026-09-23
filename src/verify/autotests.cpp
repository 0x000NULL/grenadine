// Stage 7 (a): the ps2autotests conformance runner. See autotests.h.
#include "verify/autotests.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <system_error>
#include <utility>

#include "discover/discover.h"
#include "emit/emit.h"
#include "ingest/ingest.h"
#include "lift/ir.h"
#include "lift/r5900/lift.h"
#include "link/link.h"
#include "profile/loop.h"
#include "profile/profile.h"

namespace recomp::verify::autotests {

namespace {

namespace fs = std::filesystem;

std::string slashes(const fs::path& p) {
    std::string s = p.string();
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

bool read_text(const fs::path& path, std::string& out) {
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return false;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        out.append(buf, n);
        if (n < sizeof buf) break;
    }
    const bool ok = std::ferror(f) == 0;
    std::fclose(f);
    return ok;
}

/// The line of `text` holding byte `offset` (offset < text.size()), without its '\n'.
std::string line_at(const std::string& text, size_t offset) {
    size_t begin = offset;
    while (begin > 0 && text[begin - 1] != '\n') --begin;
    size_t end = offset;
    while (end < text.size() && text[end] != '\n') ++end;
    return text.substr(begin, end - begin);
}

std::string first_line(const std::string& s) {
    const size_t nl = s.find('\n');
    return nl == std::string::npos ? s : s.substr(0, nl);
}

std::string last_nonempty_line(const std::string& s) {
    size_t end = s.size();
    while (end > 0) {
        while (end > 0 && (s[end - 1] == '\n' || s[end - 1] == '\r')) --end;
        if (end == 0) break;
        size_t begin = end;
        while (begin > 0 && s[begin - 1] != '\n') --begin;
        return s.substr(begin, end - begin);
    }
    return "";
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

/// A line for a markdown table cell: control bytes as \xNN, '|' escaped, backticks replaced so
/// the cell's code span stays closed, long lines cut with an ellipsis.
std::string md_cell_text(const std::string& line, size_t max_len = 72) {
    std::string out;
    for (const char c : line) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", static_cast<unsigned>(u));
            out += buf;
        } else if (c == '|') {
            out += "\\|";
        } else if (c == '`') {
            out += '\'';
        } else {
            out += c;
        }
        if (out.size() >= max_len) {
            out += "...";
            break;
        }
    }
    return out;
}

std::string fmt(const char* f, double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, f, v);
    return buf;
}

/// "-" without a profile loop; otherwise the rounds run, " fp" at a fixed point and the coverage
/// after each round, e.g. "2 fp (88.5% > 99.0%)".
std::string rounds_cell(const Result& r) {
    if (r.rounds_run == 0) return "-";
    std::string c = std::to_string(r.rounds_run) + (r.fixed_point ? " fp" : "");
    if (!r.round_coverage.empty()) {
        c += " (";
        for (size_t k = 0; k < r.round_coverage.size(); ++k) c += (k ? " > " : "") + fmt("%.1f%%", r.round_coverage[k] * 100.0);
        c += ")";
    }
    return c;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

const char* mode_name(Mode m) { return m == Mode::Translated ? "translated" : "interp"; }

std::vector<TestCase> find_tests(const fs::path& dir) {
    std::vector<TestCase> out;
    std::error_code ec;
    for (fs::directory_iterator g(dir, ec), gend; !ec && g != gend; g.increment(ec)) {
        if (!g->is_directory(ec)) continue;
        for (fs::directory_iterator f(g->path(), ec), fend; !ec && f != fend; f.increment(ec)) {
            const fs::path& p = f->path();
            if (p.extension() != ".elf" || !f->is_regular_file(ec)) continue;
            fs::path expected = p;
            expected.replace_extension(".expected");
            if (!fs::is_regular_file(expected, ec)) continue;
            TestCase tc;
            tc.group = g->path().filename().string();
            tc.name = p.stem().string();
            tc.elf = p;
            tc.expected = expected;
            out.push_back(std::move(tc));
        }
        ec.clear();
    }
    std::sort(out.begin(), out.end(), [](const TestCase& a, const TestCase& b) {
        return a.group != b.group ? a.group < b.group : a.name < b.name;
    });
    return out;
}

FirstDiff first_diff(const std::string& got, const std::string& want) {
    FirstDiff d;
    const size_t n = std::min(got.size(), want.size());
    size_t offset = 0;
    while (offset < n && got[offset] == want[offset]) ++offset;
    if (offset == n && got.size() == want.size()) return d;
    d.equal = false;
    d.line = static_cast<size_t>(std::count(want.begin(), want.begin() + static_cast<std::ptrdiff_t>(offset), '\n')) + 1;
    d.want = offset < want.size() ? line_at(want, offset) : "<end of output>";
    d.got = offset < got.size() ? line_at(got, offset) : "<end of output>";
    return d;
}

BuildFn pipeline_builder(const fs::path& recomp_root, int jobs, int translated_rounds, int timeout_seconds) {
    BuildParams p;
    p.recomp_root = recomp_root;
    p.jobs = jobs;
    p.translated_rounds = translated_rounds;
    p.timeout_seconds = timeout_seconds;
    return [p](const TestCase& tc, Mode mode, const fs::path& work_dir) -> BuildOutcome {
        return build_elf(tc.elf, mode, work_dir, p);
    };
}

BuildOutcome build_elf(const fs::path& elf, Mode mode, const fs::path& work_dir, const BuildParams& params) {
    const fs::path& recomp_root = params.recomp_root;
    const int jobs = params.jobs;
    BuildOutcome b;
    link::Target target;
    if (!link::target_from_triple("x86_64-linux", recomp_root, target)) {
        b.error = "no x86_64-linux target";
        return b;
    }
    const IngestResult ing = ingest(elf);
    if (!ing.ok) {
        b.error = "ingest: " + ing.error;
        return b;
    }
    const Image& image = ing.image;
    link::LinkOptions lo;
    lo.recomp_root = recomp_root;
    lo.out_dir = work_dir;
    lo.title = image.title;
    lo.jobs = jobs;
    if (mode == Mode::Translated) {
        // The same fixed-point loop as `recomp build` (src/profile/loop.h), from scratch (no
        // prior inventory); non-liftable functions are left to the interpreter as without
        // --strict. A guest that exits non-zero still yields its round's trace, so a failing
        // test keeps a coverage figure; run_built judges the final binary.
        profile::LoopOptions lp;
        lp.out_dir = work_dir;
        lp.title = image.title;
        lp.rounds = params.translated_rounds;
        lp.target = target;
        lp.link = lo;
        lp.timeout_seconds = params.timeout_seconds;
        lp.profile_frames = params.profile_frames;
        lp.profile_args = params.profile_args;
        lp.allow_guest_failure = true;
        lp.log = nullptr;
        const profile::LoopResult loop = profile::run_loop(image, lp);
        b.functions = loop.inv.functions.size();
        b.lifted = loop.lifted;
        b.tus = loop.emitted.tus.size();
        b.rounds_run = loop.rounds_run;
        b.fixed_point = loop.fixed_point;
        for (const profile::RoundStats& st : loop.rounds) b.round_coverage.push_back(st.coverage);
        if (!loop.ok) {
            b.error = "profile loop round " + std::to_string(loop.rounds_run + 1) + ": " + loop.error;
            return b;
        }
        b.binary = loop.linked.binary;
        b.ok = true;
        return b;
    }
    const Inventory inv = discover(image, nullptr, nullptr);
    b.functions = inv.functions.size();
    emit::EmitOptions eo;
    eo.out_dir = work_dir;
    eo.title = image.title;
    const emit::EmitResult emitted = emit::emit(image, {}, eo);
    if (!emitted.ok) {
        b.error = "emit: " + emitted.error;
        return b;
    }
    b.tus = emitted.tus.size();
    const link::LinkResult linked = link::link(emitted, target, lo);
    if (!linked.ok) {
        b.error = "link: " + linked.error;
        return b;
    }
    b.binary = linked.binary;
    b.ok = true;
    return b;
}

void run_built(const TestCase& tc, const fs::path& binary, const fs::path& work_dir, int timeout_seconds, Result& r) {
    std::error_code ec;
    if (!fs::is_regular_file(binary, ec)) {
        r.built = false;
        r.build_error = "binary " + slashes(binary) + " does not exist";
        return;
    }
    profile::ProfileOptions po;
    po.binary = binary;
    po.trace_path = work_dir / "run.trace.json";
    po.stdout_capture = work_dir / "run.stdout";
    po.timeout_seconds = timeout_seconds;
    // A stale capture from an earlier run must never be compared.
    fs::remove(po.stdout_capture, ec);
    fs::remove(fs::path(po.stdout_capture.string() + ".err"), ec);
    const auto t0 = std::chrono::steady_clock::now();
    const profile::ProfileResult pr = profile::profile(po);
    r.run_seconds = seconds_since(t0);
    // profile() reports ok=false when no trace was written (e.g. the timeout killed the game);
    // the exit status is still the child's.
    r.exit_code = pr.exit_code;
    r.timed_out = pr.exit_code == 124;
    r.have_trace = pr.ok;
    r.coverage = pr.ok ? pr.coverage : 0.0;
    std::string got, want, err;
    const bool have_got = read_text(po.stdout_capture, got);
    read_text(fs::path(po.stdout_capture.string() + ".err"), err);
    r.stderr_last = last_nonempty_line(err);
    if (!have_got && !pr.ok && !pr.error.empty() && r.stderr_last.empty()) r.stderr_last = pr.error;
    if (!read_text(tc.expected, want)) {
        r.diff.equal = false;
        r.diff.line = 0;
        r.diff.want = "<cannot read " + slashes(tc.expected) + ">";
        r.pass = false;
        return;
    }
    r.diff = first_diff(got, want);
    r.pass = r.exit_code == 0 && r.diff.equal;
}

std::vector<Result> run_all(const Options& opts, const BuildFn& build, std::FILE* progress) {
    std::vector<Result> results;
    const std::vector<TestCase> tests = find_tests(opts.dir);
    for (const Mode mode : opts.modes) {
        for (const TestCase& tc : tests) {
            Result r;
            r.group = tc.group;
            r.name = tc.name;
            r.mode = mode;
            const fs::path work = opts.out / mode_name(mode) / tc.group / tc.name;
            std::error_code ec;
            fs::create_directories(work, ec);
            const auto t0 = std::chrono::steady_clock::now();
            BuildOutcome b;
            if (ec) b.error = "cannot create " + slashes(work) + ": " + ec.message();
            else b = build(tc, mode, work);
            r.build_seconds = seconds_since(t0);
            r.functions = b.functions;
            r.lifted = b.lifted;
            r.rounds_run = b.rounds_run;
            r.fixed_point = b.fixed_point;
            r.round_coverage = b.round_coverage;
            r.built = b.ok;
            if (!b.ok) r.build_error = first_line(b.error.empty() ? std::string("build failed") : b.error);
            else run_built(tc, b.binary, work, opts.timeout_seconds, r);
            if (progress) {
                std::fprintf(progress, "autotests: [%s] %s/%s: %s", mode_name(mode), tc.group.c_str(), tc.name.c_str(),
                             r.pass ? "PASS" : "FAIL");
                if (!r.built) std::fprintf(progress, " (build failed: %s)", r.build_error.c_str());
                else if (r.timed_out) std::fprintf(progress, " (timeout)");
                else std::fprintf(progress, " exit %d", r.exit_code);
                if (r.built && !r.diff.equal) std::fprintf(progress, " first diff line %zu", r.diff.line);
                std::fprintf(progress, " build %.1fs run %.1fs", r.build_seconds, r.run_seconds);
                if (mode == Mode::Translated && r.have_trace) std::fprintf(progress, " coverage %.1f%%", r.coverage * 100.0);
                if (r.rounds_run > 0) {
                    std::fprintf(progress, " rounds %d%s", r.rounds_run, r.fixed_point ? " (fixed point)" : "");
                }
                std::fprintf(progress, "\n");
                std::fflush(progress);
            }
            results.push_back(std::move(r));
        }
    }
    return results;
}

Tally tally(const std::vector<Result>& results, Mode mode) {
    Tally t;
    for (const Result& r : results) {
        if (r.mode != mode) continue;
        ++t.total;
        if (r.pass) ++t.pass;
    }
    return t;
}

std::string summary_line(const std::vector<Result>& results) {
    std::string s = "autotests:";
    for (const Mode m : {Mode::Interp, Mode::Translated}) {
        const Tally t = tally(results, m);
        if (t.total == 0) continue;
        s += std::string(" ") + mode_name(m) + " " + std::to_string(t.pass) + "/" + std::to_string(t.total);
    }
    if (s == "autotests:") s += " no tests";
    return s;
}

std::string report_json(const std::vector<Result>& results) {
    std::string j = "{\n  \"summary\": {";
    bool first = true;
    for (const Mode m : {Mode::Interp, Mode::Translated}) {
        const Tally t = tally(results, m);
        if (t.total == 0) continue;
        if (!first) j += ", ";
        first = false;
        j += std::string("\"") + mode_name(m) + "\": {\"pass\": " + std::to_string(t.pass) +
             ", \"total\": " + std::to_string(t.total) + "}";
    }
    j += "},\n  \"results\": [";
    for (size_t i = 0; i < results.size(); ++i) {
        const Result& r = results[i];
        j += i == 0 ? "\n" : ",\n";
        j += "    {\"group\": \"" + json_escape(r.group) + "\", \"test\": \"" + json_escape(r.name) + "\", \"mode\": \"" +
             mode_name(r.mode) + "\"";
        j += std::string(", \"built\": ") + (r.built ? "true" : "false");
        j += ", \"build_error\": " + (r.built ? std::string("null") : "\"" + json_escape(r.build_error) + "\"");
        j += ", \"exit\": " + std::to_string(r.exit_code);
        j += std::string(", \"timed_out\": ") + (r.timed_out ? "true" : "false");
        j += std::string(", \"pass\": ") + (r.pass ? "true" : "false");
        if (r.built && !r.diff.equal) {
            j += ", \"first_diff\": {\"line\": " + std::to_string(r.diff.line) + ", \"expected\": \"" +
                 json_escape(r.diff.want) + "\", \"got\": \"" + json_escape(r.diff.got) + "\"}";
        } else {
            j += ", \"first_diff\": null";
        }
        j += ", \"stderr_last\": \"" + json_escape(r.stderr_last) + "\"";
        j += ", \"coverage\": " + (r.have_trace ? fmt("%.6f", r.coverage) : std::string("null"));
        j += ", \"build_seconds\": " + fmt("%.2f", r.build_seconds);
        j += ", \"run_seconds\": " + fmt("%.2f", r.run_seconds);
        j += ", \"functions\": " + std::to_string(r.functions) + ", \"lifted\": " + std::to_string(r.lifted);
        j += ", \"rounds_run\": " + std::to_string(r.rounds_run);
        j += std::string(", \"fixed_point\": ") + (r.fixed_point ? "true" : "false");
        j += ", \"round_coverage\": [";
        for (size_t k = 0; k < r.round_coverage.size(); ++k) j += (k ? ", " : "") + fmt("%.6f", r.round_coverage[k]);
        j += "]}";
    }
    j += results.empty() ? "]\n}\n" : "\n  ]\n}\n";
    return j;
}

std::string report_markdown(const std::vector<Result>& results) {
    std::string m;
    m += "| group | test | mode | exit | pass | first diff (line: expected / got) | coverage | build s | run s | rounds |\n";
    m += "|---|---|---|---|---|---|---|---|---|---|\n";
    for (const Result& r : results) {
        std::string exit_cell, diff_cell, cov_cell = "-";
        if (!r.built) {
            exit_cell = "build failed";
            diff_cell = "`" + md_cell_text(r.build_error) + "`";
        } else {
            exit_cell = r.timed_out ? "124 (timeout)" : std::to_string(r.exit_code);
            if (!r.diff.equal) {
                diff_cell = "L" + std::to_string(r.diff.line) + ": `" + md_cell_text(r.diff.want) + "` / `" +
                            md_cell_text(r.diff.got) + "`";
            }
            if (r.mode == Mode::Translated) cov_cell = r.have_trace ? fmt("%.1f%%", r.coverage * 100.0) : "n/a";
        }
        m += "| " + r.group + " | " + r.name + " | " + mode_name(r.mode) + " | " + exit_cell + " | " +
             (r.pass ? "yes" : "**no**") + " | " + diff_cell + " | " + cov_cell + " | " + fmt("%.1f", r.build_seconds) +
             " | " + fmt("%.1f", r.run_seconds) + " | " + rounds_cell(r) + " |\n";
    }
    m += "\n" + summary_line(results) + "\n";
    return m;
}

}  // namespace recomp::verify::autotests
