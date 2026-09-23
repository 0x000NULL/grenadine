// Stage 7: verify. See verify.h.
#include "verify/verify.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <system_error>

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

}  // namespace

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
