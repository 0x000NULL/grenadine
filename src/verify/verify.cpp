// Stage 7: verify. See verify.h.
#include "verify/verify.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <thread>
#endif

#include "profile/profile.h"

namespace recomp::verify {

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

/// The line of `text` containing byte `offset` (without its newline); the text's last line when
/// `offset` is past the end.
std::string line_at(const std::string& text, size_t offset) {
    if (text.empty()) return "";
    if (offset >= text.size()) offset = text.size() - 1;
    size_t begin = offset;
    while (begin > 0 && text[begin - 1] != '\n') --begin;
    size_t end = offset;
    while (end < text.size() && text[end] != '\n') ++end;
    return text.substr(begin, end - begin);
}

/// Printable rendering of a line for a report: control bytes as \xNN so a stray CR shows up.
std::string printable(const std::string& line) {
    std::string out;
    for (const char c : line) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", static_cast<unsigned>(u));
            out += buf;
        } else {
            out += c;
        }
    }
    return out;
}

/// Splits `text` into lines (without their '\n').
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> out;
    size_t begin = 0;
    while (begin < text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) end = text.size();
        out.push_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return out;
}

/// The unsigned integer after `"key":` in `line`; false when absent.
bool field_u64(const std::string& line, const char* key, unsigned long long& out) {
    const std::string k = std::string("\"") + key + "\":";
    const size_t p = line.find(k);
    if (p == std::string::npos) return false;
    size_t i = p + k.size();
    if (i >= line.size() || line[i] < '0' || line[i] > '9') return false;
    unsigned long long v = 0;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') v = v * 10 + static_cast<unsigned>(line[i++] - '0');
    out = v;
    return true;
}

/// The string after `"key":"` in `line`; empty when absent.
std::string field_str(const std::string& line, const char* key) {
    const std::string k = std::string("\"") + key + "\":\"";
    const size_t p = line.find(k);
    if (p == std::string::npos) return "";
    const size_t b = p + k.size();
    const size_t e = line.find('"', b);
    return e == std::string::npos ? "" : line.substr(b, e - b);
}

/// Recursive copy of `from` into the (new) directory `to`; false with `err` on failure.
bool copy_tree(const fs::path& from, const fs::path& to, std::string& err) {
    std::error_code ec;
    fs::remove_all(to, ec);
    fs::create_directories(to, ec);
    if (ec) {
        err = "cannot create " + slashes(to) + ": " + ec.message();
        return false;
    }
    if (from.empty()) return true;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        err = "cannot copy " + slashes(from) + " to " + slashes(to) + ": " + ec.message();
        return false;
    }
    return true;
}

}  // namespace

long long hash_json_first_diff(const std::string& a, const std::string& b) {
    if (a == b) return -1;
    const std::vector<std::string> la = split_lines(a), lb = split_lines(b);
    const size_t n = std::max(la.size(), lb.size());
    for (size_t i = 0; i < n; ++i) {
        const std::string* x = i < la.size() ? &la[i] : nullptr;
        const std::string* y = i < lb.size() ? &lb[i] : nullptr;
        if (x && y && *x == *y) continue;
        // A frame record line starts with {"frame":N ; the final record is on the "final" line.
        for (const std::string* line : {x, y}) {
            if (!line || line->rfind("{\"frame\":", 0) != 0) continue;
            unsigned long long f = 0;
            if (field_u64(*line, "frame", f)) return static_cast<long long>(f);
        }
        return 0;
    }
    return 0;
}

bool hash_json_summary(const std::string& text, std::uint64_t& frame_records, std::string& state_sha256,
                       std::string& stdout_sha256) {
    if (text.rfind("{\"format\":\"recomp-hash-1\"", 0) != 0) return false;
    frame_records = 0;
    state_sha256.clear();
    stdout_sha256.clear();
    for (const std::string& line : split_lines(text)) {
        if (line.rfind("{\"frame\":", 0) == 0) ++frame_records;
        if (line.rfind("\"final\":", 0) == 0) {
            state_sha256 = field_str(line, "state_sha256");
            stdout_sha256 = field_str(line, "stdout_sha256");
        }
    }
    return true;
}

DeterminismReport verify_determinism_hash(const DeterminismOptions& opts) {
    DeterminismReport rep;
    const int runs = std::max(opts.runs, 2);
    std::error_code ec;
    fs::create_directories(opts.work_dir, ec);
    if (ec) {
        rep.detail = "verify: cannot create " + slashes(opts.work_dir) + ": " + ec.message();
        return rep;
    }
    struct Run {
        profile::ProfileOptions po;
        profile::ProfileResult pr;
        fs::path hash;
        std::string setup_error;
    };
    std::vector<Run> rs(static_cast<size_t>(runs));
    for (int i = 0; i < runs; ++i) {
        Run& r = rs[static_cast<size_t>(i)];
        const fs::path dir = opts.work_dir / ("run" + std::to_string(i + 1));
        fs::remove_all(dir, ec);
        const fs::path host = dir / "host";
        if (!copy_tree(opts.host_dir, host, r.setup_error)) continue;
        r.hash = dir / "hash.json";
        r.po.binary = opts.binary;
        r.po.trace_path = dir / "trace.json";
        r.po.stdout_capture = dir / "stdout";
        r.po.timeout_seconds = opts.timeout_seconds;
        r.po.frames = static_cast<int>(std::min<std::uint64_t>(opts.frames, 1000000000u));
        r.po.extra_args = {"--deterministic", "--hash-out", slashes(fs::absolute(r.hash, ec)), "--host-dir",
                           slashes(fs::absolute(host, ec))};
        if (opts.no_translate) r.po.extra_args.push_back("--no-translate");
        if (opts.audio_wav) {
            r.po.extra_args.push_back("--audio-wav");
            r.po.extra_args.push_back(slashes(fs::absolute(dir / "audio.wav", ec)));
        }
        // Every run gets its own fresh, empty memory card folder (created by the guest's first card
        // access), unless the caller names one: a guest that saves starts from the same card.
        if (std::find(opts.extra_args.begin(), opts.extra_args.end(), "--mc-dir") == opts.extra_args.end()) {
            r.po.extra_args.push_back("--mc-dir");
            r.po.extra_args.push_back(slashes(fs::absolute(dir / "memcard", ec)));
        }
        for (const std::string& a : opts.extra_args) r.po.extra_args.push_back(a);
    }
    auto run_one = [](Run* r) {
        if (r->setup_error.empty()) r->pr = profile::profile(r->po);
    };
#ifndef _WIN32
    const int jobs = std::max(1, opts.jobs);
    for (int base = 0; base < runs; base += jobs) {
        std::vector<std::thread> ts;
        for (int i = base; i < std::min(runs, base + jobs); ++i) ts.emplace_back(run_one, &rs[static_cast<size_t>(i)]);
        for (std::thread& t : ts) t.join();
    }
#else
    for (Run& r : rs) run_one(&r);
#endif

    std::string first;
    for (int i = 0; i < runs; ++i) {
        const Run& r = rs[static_cast<size_t>(i)];
        const std::string tag = "run" + std::to_string(i + 1);
        rep.exit_codes.push_back(r.pr.exit_code);
        rep.stdout_paths.push_back(r.po.stdout_capture);
        rep.hash_paths.push_back(r.hash);
        rep.trace_paths.push_back(r.po.trace_path);
        if (!r.setup_error.empty()) {
            rep.detail = "verify: " + tag + ": " + r.setup_error;
            return rep;
        }
        if (!r.pr.ok) {
            rep.detail = "verify: " + tag + ": " + r.pr.error;
            return rep;
        }
        std::string text;
        if (!read_text(r.hash, text)) {
            rep.detail = "verify: " + tag + " (exit " + std::to_string(r.pr.exit_code) + ") wrote no " + slashes(r.hash);
            return rep;
        }
        if (i == 0) {
            first = std::move(text);
            if (!hash_json_summary(first, rep.frame_records, rep.final_state_sha256, rep.final_stdout_sha256)) {
                rep.detail = "verify: " + slashes(r.hash) + " is not a recomp hash file";
                return rep;
            }
            continue;
        }
        if (r.pr.exit_code != rep.exit_codes[0]) {
            rep.detail = "verify: exit code differs: run1 " + std::to_string(rep.exit_codes[0]) + ", " + tag + " " +
                         std::to_string(r.pr.exit_code);
            rep.first_diff_run = i + 1;
            return rep;
        }
        const long long d = hash_json_first_diff(first, text);
        if (d >= 0) {
            rep.first_diff_frame = d;
            rep.first_diff_run = i + 1;
            rep.detail = "verify: hash.json of " + tag + " differs from run1 " +
                         (d > 0 ? "first at frame " + std::to_string(d) : std::string("in the final record")) + " (" +
                         slashes(r.hash) + " vs " + slashes(rs[0].hash) + ")";
            return rep;
        }
    }
    rep.pass = true;
    return rep;
}

VerifyReport compare_bytes(const std::string& got, const std::string& want, const std::string& got_name,
                           const std::string& want_name) {
    VerifyReport rep;
    const size_t n = std::min(got.size(), want.size());
    size_t offset = 0;
    while (offset < n && got[offset] == want[offset]) ++offset;
    if (offset == n && got.size() == want.size()) {
        rep.pass = true;
        return rep;
    }
    rep.detail = "differs at byte " + std::to_string(offset) + " (" + got_name + " " + std::to_string(got.size()) +
                 " bytes, " + want_name + " " + std::to_string(want.size()) + " bytes)\n";
    if (offset >= got.size()) rep.detail += got_name + ": <end of file>\n";
    else rep.detail += got_name + ": " + printable(line_at(got, offset)) + "\n";
    if (offset >= want.size()) rep.detail += want_name + ": <end of file>\n";
    else rep.detail += want_name + ": " + printable(line_at(want, offset)) + "\n";
    return rep;
}

VerifyReport verify_stdout(const fs::path& captured_stdout, const fs::path& expected) {
    VerifyReport rep;
    std::string got, want;
    if (!read_text(captured_stdout, got)) {
        rep.detail = "verify: cannot read captured stdout " + slashes(captured_stdout);
        return rep;
    }
    if (!read_text(expected, want)) {
        rep.detail = "verify: cannot read expected output " + slashes(expected);
        return rep;
    }
    rep = compare_bytes(got, want, "got", "want");
    if (!rep.pass) rep.detail = "verify: stdout " + slashes(captured_stdout) + " vs " + slashes(expected) + " " + rep.detail;
    return rep;
}

VerifyReport verify_determinism(const fs::path& binary, const fs::path& work_dir, int runs) {
    VerifyReport rep;
    runs = std::max(runs, 2);
    std::error_code ec;
    fs::create_directories(work_dir, ec);
    if (ec) {
        rep.detail = "verify: cannot create " + slashes(work_dir) + ": " + ec.message();
        return rep;
    }
    std::string first_stdout, first_trace;
    int first_exit = 0;
    for (int i = 0; i < runs; ++i) {
        const std::string tag = "run" + std::to_string(i + 1);
        profile::ProfileOptions po;
        po.binary = binary;
        po.trace_path = work_dir / (tag + ".trace.json");
        po.stdout_capture = work_dir / (tag + ".stdout");
        const profile::ProfileResult pr = profile::profile(po);
        if (!pr.ok) {
            rep.detail = "verify: " + tag + ": " + pr.error;
            return rep;
        }
        std::string out, trace;
        if (!read_text(po.stdout_capture, out) || !read_text(po.trace_path, trace)) {
            rep.detail = "verify: " + tag + ": cannot read back its stdout/trace under " + slashes(work_dir);
            return rep;
        }
        if (i == 0) {
            first_stdout = std::move(out);
            first_trace = std::move(trace);
            first_exit = pr.exit_code;
            continue;
        }
        if (pr.exit_code != first_exit) {
            rep.detail = "verify: exit code differs: run1 " + std::to_string(first_exit) + ", " + tag + " " +
                         std::to_string(pr.exit_code);
            return rep;
        }
        VerifyReport c = compare_bytes(out, first_stdout, tag, "run1");
        if (!c.pass) {
            rep.detail = "verify: stdout not deterministic: " + c.detail;
            return rep;
        }
        c = compare_bytes(trace, first_trace, tag, "run1");
        if (!c.pass) {
            rep.detail = "verify: trace.json not deterministic: " + c.detail;
            return rep;
        }
    }
    rep.pass = true;
    return rep;
}

}  // namespace recomp::verify
