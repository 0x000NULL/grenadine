// Stage 6: profile. See profile.h.
#include "profile/profile.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>

#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace recomp::profile {

namespace {

namespace fs = std::filesystem;

std::string slashes(const fs::path& p) {
    std::string s = p.string();
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

/// Argument quoting for std::system (same rule as stage 5): double quotes work for /bin/sh and
/// cmd.exe alike as long as the value holds no double quote, which is rejected up front.
std::string quoted(const std::string& s) { return "\"" + s + "\""; }

bool has_quote(const fs::path& p) { return p.string().find('"') != std::string::npos; }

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

/// The unsigned integer following `"key":` in `text`; absent key = 0 and true, malformed = false.
bool read_u64_field(const std::string& text, const char* key, u64& out) {
    out = 0;
    const std::string quoted_key = std::string("\"") + key + "\"";
    const size_t k = text.find(quoted_key);
    if (k == std::string::npos) return true;
    size_t p = k + quoted_key.size();
    auto skip_ws = [&]() {
        while (p < text.size() && (text[p] == ' ' || text[p] == '\n' || text[p] == '\r' || text[p] == '\t')) ++p;
    };
    skip_ws();
    if (p >= text.size() || text[p] != ':') return false;
    ++p;
    skip_ws();
    if (p >= text.size() || text[p] < '0' || text[p] > '9') return false;
    u64 v = 0;
    while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
        const u64 digit = static_cast<u64>(text[p] - '0');
        if (v > (~0ull - digit) / 10) return false;  // overflow
        v = v * 10 + digit;
        ++p;
    }
    out = v;
    return true;
}

/// std::system's return value as the child's exit status: WEXITSTATUS on POSIX (a signal death
/// is reported as 128 + signal, the shell convention), the raw value on Windows.
int exit_status(int rc) {
#ifdef _WIN32
    return rc;
#else
    if (rc == -1) return -1;
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    if (WIFSIGNALED(rc)) return 128 + WTERMSIG(rc);
    return rc;
#endif
}

}  // namespace

double coverage(const rt::Trace& trace) {
    if (trace.cycles_total == 0) return 0.0;
    return static_cast<double>(trace.cycles_translated) / static_cast<double>(trace.cycles_total);
}

bool load_trace(const fs::path& path, rt::Trace& out) {
    rt::Trace t;
    if (!rt::trace_load_json(path, t)) return false;
    std::string text;
    if (!read_text(path, text)) return false;
    if (!read_u64_field(text, "cycles_total", t.cycles_total)) return false;
    if (!read_u64_field(text, "cycles_translated", t.cycles_translated)) return false;
    out = std::move(t);
    return true;
}

ProfileResult profile(const ProfileOptions& opts) {
    ProfileResult res;
    std::error_code ec;

    if (opts.binary.empty() || !fs::is_regular_file(opts.binary, ec)) {
        res.error = "profile: binary '" + slashes(opts.binary) + "' does not exist";
        return res;
    }
    if (opts.trace_path.empty()) {
        res.error = "profile: no trace path";
        return res;
    }
    const fs::path trace_path = fs::absolute(opts.trace_path, ec);
    const fs::path stdout_capture =
        opts.stdout_capture.empty() ? fs::path(trace_path.string() + ".stdout") : fs::absolute(opts.stdout_capture, ec);
    const fs::path stderr_capture = fs::path(stdout_capture.string() + ".err");
    const fs::path binary = fs::absolute(opts.binary, ec);
    if (has_quote(binary) || has_quote(trace_path) || has_quote(stdout_capture)) {
        res.error = "profile: paths must not contain double quotes";
        return res;
    }
    for (const std::string& a : opts.extra_args) {
        if (a.find('"') != std::string::npos) {
            res.error = "profile: runtime arguments must not contain double quotes";
            return res;
        }
    }
    for (const fs::path& p : {trace_path, stdout_capture}) {
        const fs::path dir = p.parent_path();
        if (dir.empty()) continue;
        fs::create_directories(dir, ec);
        if (ec) {
            res.error = "profile: cannot create " + slashes(dir) + ": " + ec.message();
            return res;
        }
    }
    // A stale trace from an earlier run must never be mistaken for this run's.
    fs::remove(trace_path, ec);

    std::string cmd;
#ifndef _WIN32
    if (opts.timeout_seconds > 0 && fs::is_regular_file("/usr/bin/timeout", ec)) {
        cmd += "/usr/bin/timeout " + std::to_string(opts.timeout_seconds) + " ";
    }
#endif
    cmd += quoted(slashes(binary)) + " --headless";
    if (opts.frames > 0) cmd += " --frames " + std::to_string(opts.frames);
    cmd += " --trace " +
           quoted(slashes(trace_path));
    for (const std::string& a : opts.extra_args) cmd += " " + quoted(a);
    cmd += " > " + quoted(slashes(stdout_capture)) + " 2> " + quoted(slashes(stderr_capture));

    const int rc = std::system(cmd.c_str());
    res.exit_code = exit_status(rc);
    if (rc == -1) {
        res.error = "profile: cannot run " + slashes(binary);
        return res;
    }
    if (!load_trace(trace_path, res.trace)) {
        res.error = "profile: " + slashes(binary) + " (exit " + std::to_string(res.exit_code) + ") wrote no readable trace at " +
                    slashes(trace_path);
        return res;
    }
    res.coverage = coverage(res.trace);
    res.ok = true;
    return res;
}

}  // namespace recomp::profile
