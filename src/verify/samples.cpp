// Stage 7: the ps2sdk samples runner. See samples.h.
#include "verify/samples.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <system_error>
#include <utility>

#include "profile/profile.h"
#include "verify/verify.h"

namespace recomp::verify::samples {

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

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

std::string first_line(const std::string& s) {
    const size_t nl = s.find('\n');
    return nl == std::string::npos ? s : s.substr(0, nl);
}

std::string last_nonempty_line(const std::string& s) {
    size_t end = s.size();
    while (end > 0 && (s[end - 1] == '\n' || s[end - 1] == '\r')) --end;
    size_t begin = end;
    while (begin > 0 && s[begin - 1] != '\n') --begin;
    return s.substr(begin, end - begin);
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

std::string md_cell_text(const std::string& line, size_t max_len = 60) {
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

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string short_sha(const std::string& s) { return s.size() > 12 ? s.substr(0, 12) : s; }

}  // namespace

bool parse_spec(const std::string& text, const fs::path& base, Spec& out, std::string& error) {
    Spec s;
    size_t begin = 0;
    int line_no = 0;
    while (begin <= text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(begin, end - begin);
        begin = end + 1;
        ++line_no;
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        line = trim(line);
        if (line.empty()) {
            if (end == text.size()) break;
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            error = "line " + std::to_string(line_no) + ": expected `key = value`";
            return false;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        if (key == "frames") {
            if (value.empty() || value.size() > 9 || value.find_first_not_of("0123456789") != std::string::npos) {
                error = "line " + std::to_string(line_no) + ": frames must be a number, got '" + value + "'";
                return false;
            }
            s.frames = std::stoull(value);
        } else if (key == "host") {
            if (value.empty()) {
                error = "line " + std::to_string(line_no) + ": host needs a directory";
                return false;
            }
            s.host = (base / value).lexically_normal();
        } else if (key == "pad") {
            if (value.empty()) {
                error = "line " + std::to_string(line_no) + ": pad needs a pad script file";
                return false;
            }
            s.pad = (base / value).lexically_normal();
        } else if (key == "audio") {
            if (value != "wav") {
                error = "line " + std::to_string(line_no) + ": audio must be 'wav', got '" + value + "'";
                return false;
            }
            s.audio_wav = true;
        } else {
            error = "line " + std::to_string(line_no) + ": unknown key '" + key + "' (frames, host, pad, audio)";
            return false;
        }
        if (end == text.size()) break;
    }
    out = s;
    return true;
}

std::vector<Sample> find_samples(const fs::path& dir) {
    std::vector<Sample> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        if (p.extension() != ".elf" || !it->is_regular_file(ec)) continue;
        fs::path spec = p;
        spec.replace_extension(".run");
        if (!fs::is_regular_file(spec, ec)) continue;
        Sample s;
        s.name = p.stem().string();
        s.elf = p;
        s.spec_file = spec;
        fs::path expected = p;
        expected.replace_extension(".expected");
        if (fs::is_regular_file(expected, ec)) s.expected = expected;
        out.push_back(std::move(s));
    }
    std::sort(out.begin(), out.end(), [](const Sample& a, const Sample& b) { return a.name < b.name; });
    return out;
}

std::vector<Result> run_all(const Options& opts, const fs::path& recomp_root, std::FILE* progress) {
    std::vector<Result> results;
    const std::vector<Sample> samples = find_samples(opts.dir);
    for (const Mode mode : opts.modes) {
        for (const Sample& smp : samples) {
            Result r;
            r.name = smp.name;
            r.mode = mode;
            const fs::path work = opts.out / autotests::mode_name(mode) / smp.name;
            std::error_code ec;
            fs::create_directories(work, ec);

            Spec spec;
            std::string text, err;
            if (ec) {
                r.error = "cannot create " + slashes(work) + ": " + ec.message();
            } else if (!read_text(smp.spec_file, text) || !parse_spec(text, opts.dir, spec, err)) {
                r.error = slashes(smp.spec_file) + ": " + (err.empty() ? "cannot read" : err);
            }
            r.frames = spec.frames;

            // 1. build (translated: the profile runs see the spec's frames and a copy of its host dir).
            if (r.error.empty()) {
                autotests::BuildParams bp;
                bp.recomp_root = recomp_root;
                bp.jobs = opts.jobs;
                bp.translated_rounds = std::min(opts.translated_rounds, 5);
                bp.timeout_seconds = opts.timeout_seconds;
                bp.profile_frames = static_cast<int>(spec.frames);
                const fs::path profile_host = work / "profile-host";
                fs::remove_all(profile_host, ec);
                fs::create_directories(profile_host, ec);
                if (!spec.host.empty()) {
                    fs::copy(spec.host, profile_host, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
                }
                bp.profile_args = {"--host-dir", slashes(fs::absolute(profile_host, ec))};
                if (!spec.pad.empty()) {
                    bp.profile_args.push_back("--pad-script");
                    bp.profile_args.push_back(slashes(fs::absolute(spec.pad, ec)));
                }
                const auto t0 = std::chrono::steady_clock::now();
                const autotests::BuildOutcome b = autotests::build_elf(smp.elf, mode, work / "build", bp);
                r.build_seconds = seconds_since(t0);
                r.rounds_run = b.rounds_run;
                r.fixed_point = b.fixed_point;
                r.round_coverage = b.round_coverage;
                r.built = b.ok;
                if (!b.ok) {
                    r.error = first_line(b.error.empty() ? std::string("build failed") : b.error);
                } else {
                    // 2. the determinism runs.
                    DeterminismOptions d;
                    d.binary = b.binary;
                    d.work_dir = work / "runs";
                    d.runs = opts.runs;
                    d.frames = spec.frames;
                    d.no_translate = mode == Mode::Interp;
                    d.host_dir = spec.host;
                    if (!spec.pad.empty()) d.extra_args = {"--pad-script", slashes(fs::absolute(spec.pad, ec))};
                    d.audio_wav = spec.audio_wav;
                    d.timeout_seconds = opts.timeout_seconds;
                    d.jobs = opts.jobs;
                    const auto t1 = std::chrono::steady_clock::now();
                    const DeterminismReport rep = verify_determinism_hash(d);
                    r.run_seconds = seconds_since(t1);
                    r.runs = static_cast<int>(rep.exit_codes.size());
                    r.exit_codes = rep.exit_codes;
                    r.exit_ok = !rep.exit_codes.empty() &&
                                std::all_of(rep.exit_codes.begin(), rep.exit_codes.end(), [](int c) { return c == 0; });
                    r.deterministic = rep.pass;
                    r.first_diff_frame = rep.first_diff_frame;
                    r.frame_records = rep.frame_records;
                    r.state_sha256 = rep.final_state_sha256;
                    r.stdout_sha256 = rep.final_stdout_sha256;
                    if (!rep.pass) r.error = first_line(rep.detail);
                    std::string got, errtxt;
                    const bool have_got = !rep.stdout_paths.empty() && read_text(rep.stdout_paths[0], got);
                    r.stdout_bytes = got.size();
                    if (!rep.stdout_paths.empty()) {
                        read_text(fs::path(rep.stdout_paths[0].string() + ".err"), errtxt);
                        r.stderr_last = last_nonempty_line(errtxt);
                    }
                    if (!rep.trace_paths.empty()) {
                        rt::Trace t;
                        if (profile::load_trace(rep.trace_paths[0], t)) {
                            r.have_trace = true;
                            r.coverage = profile::coverage(t);
                        }
                    }
                    // 3. stdout against the .expected.
                    if (!smp.expected.empty()) {
                        r.have_expected = true;
                        std::string want;
                        if (!read_text(smp.expected, want)) {
                            r.diff.equal = false;
                            r.diff.want = "<cannot read " + slashes(smp.expected) + ">";
                        } else {
                            r.diff = autotests::first_diff(have_got ? got : std::string(), want);
                        }
                        r.expected_ok = have_got && r.diff.equal;
                    }
                }
            }
            r.pass = r.built && r.exit_ok && r.deterministic && (!r.have_expected || r.expected_ok);
            if (progress) {
                std::fprintf(progress, "samples: [%s] %s: %s", autotests::mode_name(mode), smp.name.c_str(),
                             r.pass ? "PASS" : "FAIL");
                if (!r.built) {
                    std::fprintf(progress, " (%s)", r.error.c_str());
                } else {
                    std::fprintf(progress, " exits");
                    for (const int c : r.exit_codes) std::fprintf(progress, " %d", c);
                    std::fprintf(progress, ", %s", r.deterministic ? "deterministic" : "NOT deterministic");
                    if (r.have_expected) std::fprintf(progress, ", expected %s", r.expected_ok ? "ok" : "DIFFERS");
                    if (mode == Mode::Translated && r.have_trace) std::fprintf(progress, ", coverage %.2f%%", r.coverage * 100.0);
                    std::fprintf(progress, ", build %.1fs runs %.1fs", r.build_seconds, r.run_seconds);
                    if (!r.error.empty()) std::fprintf(progress, " [%s]", r.error.c_str());
                }
                std::fprintf(progress, "\n");
                std::fflush(progress);
            }
            results.push_back(std::move(r));
        }
    }
    return results;
}

autotests::Tally tally(const std::vector<Result>& results, Mode mode) {
    autotests::Tally t;
    for (const Result& r : results) {
        if (r.mode != mode) continue;
        ++t.total;
        if (r.pass) ++t.pass;
    }
    return t;
}

std::string summary_line(const std::vector<Result>& results) {
    std::string s = "samples:";
    for (const Mode m : {Mode::Interp, Mode::Translated}) {
        const autotests::Tally t = tally(results, m);
        if (t.total == 0) continue;
        s += std::string(" ") + autotests::mode_name(m) + " " + std::to_string(t.pass) + "/" + std::to_string(t.total);
    }
    if (s == "samples:") s += " no samples";
    return s;
}

std::string report_json(const std::vector<Result>& results) {
    std::string j = "{\n  \"summary\": {";
    bool first = true;
    for (const Mode m : {Mode::Interp, Mode::Translated}) {
        const autotests::Tally t = tally(results, m);
        if (t.total == 0) continue;
        if (!first) j += ", ";
        first = false;
        j += std::string("\"") + autotests::mode_name(m) + "\": {\"pass\": " + std::to_string(t.pass) +
             ", \"total\": " + std::to_string(t.total) + "}";
    }
    j += "},\n  \"results\": [";
    for (size_t i = 0; i < results.size(); ++i) {
        const Result& r = results[i];
        j += i == 0 ? "\n" : ",\n";
        j += "    {\"sample\": \"" + json_escape(r.name) + "\", \"mode\": \"" + autotests::mode_name(r.mode) + "\"";
        j += ", \"frames\": " + std::to_string(r.frames);
        j += std::string(", \"built\": ") + (r.built ? "true" : "false");
        j += ", \"error\": " + (r.error.empty() ? std::string("null") : "\"" + json_escape(r.error) + "\"");
        j += ", \"exits\": [";
        for (size_t k = 0; k < r.exit_codes.size(); ++k) j += (k ? ", " : "") + std::to_string(r.exit_codes[k]);
        j += "]";
        j += std::string(", \"deterministic\": ") + (r.deterministic ? "true" : "false");
        j += ", \"first_diff_frame\": " + (r.first_diff_frame < 0 ? std::string("null") : std::to_string(r.first_diff_frame));
        j += ", \"expected\": " + std::string(!r.have_expected ? "null" : (r.expected_ok ? "true" : "false"));
        if (r.have_expected && !r.diff.equal) {
            j += ", \"first_diff\": {\"line\": " + std::to_string(r.diff.line) + ", \"expected\": \"" +
                 json_escape(r.diff.want) + "\", \"got\": \"" + json_escape(r.diff.got) + "\"}";
        }
        j += ", \"frame_records\": " + std::to_string(r.frame_records);
        j += ", \"state_sha256\": \"" + r.state_sha256 + "\", \"stdout_sha256\": \"" + r.stdout_sha256 + "\"";
        j += ", \"stdout_bytes\": " + std::to_string(r.stdout_bytes);
        j += ", \"coverage\": " + (r.have_trace && r.mode == Mode::Translated ? fmt("%.6f", r.coverage) : std::string("null"));
        j += ", \"rounds_run\": " + std::to_string(r.rounds_run);
        j += std::string(", \"fixed_point\": ") + (r.fixed_point ? "true" : "false");
        j += ", \"round_coverage\": [";
        for (size_t k = 0; k < r.round_coverage.size(); ++k) j += (k ? ", " : "") + fmt("%.6f", r.round_coverage[k]);
        j += "]";
        j += ", \"build_seconds\": " + fmt("%.2f", r.build_seconds) + ", \"run_seconds\": " + fmt("%.2f", r.run_seconds);
        j += ", \"stderr_last\": \"" + json_escape(r.stderr_last) + "\"";
        j += std::string(", \"pass\": ") + (r.pass ? "true" : "false") + "}";
    }
    j += results.empty() ? "]\n}\n" : "\n  ]\n}\n";
    return j;
}

std::string report_markdown(const std::vector<Result>& results) {
    std::string m;
    m += "| sample | mode | frames | exits | deterministic | expected | stdout B | final state | final stdout | coverage | rounds | build s | runs s | pass |\n";
    m += "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
    for (const Result& r : results) {
        std::string exits, det, exp, cov = "-", rounds = "-";
        if (!r.built) {
            exits = "build failed: `" + md_cell_text(r.error) + "`";
        } else {
            for (size_t k = 0; k < r.exit_codes.size(); ++k) exits += (k ? " " : "") + std::to_string(r.exit_codes[k]);
            det = r.deterministic ? "yes (" + std::to_string(r.runs) + " runs, " + std::to_string(r.frame_records) + " frame records)"
                                  : (r.first_diff_frame > 0 ? "**no**: frame " + std::to_string(r.first_diff_frame)
                                                            : "**no**: `" + md_cell_text(r.error) + "`");
            if (!r.have_expected) exp = "-";
            else if (r.expected_ok) exp = "match";
            else exp = "**L" + std::to_string(r.diff.line) + "**: `" + md_cell_text(r.diff.want) + "` / `" + md_cell_text(r.diff.got) + "`";
            if (r.mode == Mode::Translated && r.have_trace) cov = fmt("%.2f%%", r.coverage * 100.0);
            if (r.rounds_run > 0) {
                rounds = std::to_string(r.rounds_run) + (r.fixed_point ? " fp" : "");
            }
        }
        m += "| " + r.name + " | " + autotests::mode_name(r.mode) + " | " + std::to_string(r.frames) + " | " + exits + " | " +
             det + " | " + exp + " | " + std::to_string(r.stdout_bytes) + " | `" + short_sha(r.state_sha256) + "` | `" +
             short_sha(r.stdout_sha256) + "` | " + cov + " | " + rounds + " | " + fmt("%.1f", r.build_seconds) + " | " +
             fmt("%.1f", r.run_seconds) + " | " + (r.pass ? "yes" : "**no**") + " |\n";
    }
    m += "\n" + summary_line(results) + "\n";
    return m;
}

}  // namespace recomp::verify::samples
