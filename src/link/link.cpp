// Stage 5: link. See link.h.
#include "link/link.h"

#include "emit/emit.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace recomp::link {

namespace {

namespace fs = std::filesystem;

/// Forward slashes everywhere: CMake accepts them on every host and the generated text stays
/// identical across platforms.
std::string slashes(const fs::path& p) {
    std::string s = p.string();
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

/// Argument quoting for std::system: double quotes work for /bin/sh and cmd.exe alike as long as
/// the value itself holds no double quote (paths here never do; one is rejected up front).
std::string quoted(const std::string& s) { return "\"" + s + "\""; }

bool has_quote(const fs::path& p) { return p.string().find('"') != std::string::npos; }

std::string read_text(const fs::path& path) {
    std::string out;
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return out;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        out.append(buf, n);
        if (n < sizeof buf) break;
    }
    std::fclose(f);
    return out;
}

bool write_text(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

/// The last `n` lines of `text`, for error messages.
std::string tail_lines(const std::string& text, size_t n) {
    size_t pos = text.size();
    size_t lines = 0;
    while (pos > 0) {
        if (text[pos - 1] == '\n' && pos != text.size()) {
            if (++lines == n) break;
        }
        --pos;
    }
    return text.substr(pos);
}

/// Runs `cmd` with stdout+stderr redirected into `log` (appended when `append`). Returns the
/// process exit status as std::system reports it (0 = success).
int run_logged(const std::string& cmd, const fs::path& log, bool append) {
    const std::string full = cmd + (append ? " >> " : " > ") + quoted(slashes(log)) + " 2>&1";
    const int rc = std::system(full.c_str());
    return rc;
}

/// The directory the running executable lives in, or empty when the host gives no answer.
fs::path executable_dir() {
    std::error_code ec;
#ifdef _WIN32
    wchar_t buf[32768];
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return {};
    const fs::path exe(std::wstring(buf, n));
#else
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (ec) return {};
#endif
    const fs::path abs = fs::absolute(exe, ec);
    if (ec) return {};
    return abs.parent_path();
}

/// Walks from `start` upwards; the first recomp root wins.
fs::path root_above(fs::path start) {
    std::error_code ec;
    fs::path dir = fs::weakly_canonical(start, ec);
    if (ec) dir = start;
    while (!dir.empty()) {
        if (is_recomp_root(dir)) return dir;
        const fs::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return {};
}

/// True when a program named `name` (or `name.exe` on Windows) is on PATH: used to hand the
/// generated project the same ccache the host tool builds with, when there is one.
bool on_path(const char* name) {
    const char* path = std::getenv("PATH");
    if (!path) return false;
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    const std::string all = path;
    size_t begin = 0;
    std::error_code ec;
    while (begin <= all.size()) {
        const size_t end = all.find(sep, begin);
        const std::string dir = all.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!dir.empty()) {
            const fs::path candidate = fs::path(dir) / name;
            if (fs::is_regular_file(candidate, ec)) return true;
#ifdef _WIN32
            if (fs::is_regular_file(fs::path(dir) / (std::string(name) + ".exe"), ec)) return true;
#endif
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return false;
}

std::vector<std::string> canonical_tus(const std::vector<std::string>& tus) {
    std::vector<std::string> all = tus;
    all.push_back("gen/dispatch_table.cpp");
    all.push_back("gen/image.cpp");
    for (std::string& s : all) std::replace(s.begin(), s.end(), '\\', '/');
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    return all;
}

}  // namespace

const std::vector<std::string>& known_triples() {
    static const std::vector<std::string> triples = {"x86_64-linux", "x86_64-windows"};
    return triples;
}

bool target_from_triple(std::string_view triple, const fs::path& recomp_root, Target& out) {
    Target t;
    if (triple == "x86_64-linux") {
        t.exe_suffix = "";
    } else if (triple == "x86_64-windows") {
        t.exe_suffix = ".exe";
    } else {
        return false;
    }
    t.triple = std::string(triple);
    t.toolchain_file = recomp_root / "cmake" / ("toolchain-" + t.triple + ".cmake");
    out = std::move(t);
    return true;
}

bool is_recomp_root(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / "cmake" / "game.cmake", ec);
}

fs::path find_recomp_root() {
    // 1. Explicit override.
    if (const char* env = std::getenv("RECOMP_ROOT")) {
        std::error_code ec;
        const fs::path r = fs::weakly_canonical(fs::path(env), ec);
        if (!ec && is_recomp_root(r)) return r;
        if (is_recomp_root(fs::path(env))) return fs::path(env);
    }
    // 2. The checkout this tool was compiled from (dev builds; may be gone for a shipped tool,
    //    in which case the walk from the executable below takes over).
#ifdef RECOMP_BUILD_SOURCE_DIR
    {
        const fs::path r(RECOMP_BUILD_SOURCE_DIR);
        if (is_recomp_root(r)) return r;
    }
#endif
    // 3. Walk up from the executable (build/<preset>/recomp inside a checkout).
    const fs::path exe_dir = executable_dir();
    if (!exe_dir.empty()) {
        const fs::path r = root_above(exe_dir);
        if (!r.empty()) return r;
    }
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (!ec) return root_above(cwd);
    return {};
}

std::string game_cmakelists(const std::vector<std::string>& tus, const fs::path& recomp_root,
                            const std::string& title) {
    std::string s;
    s += "# Generated by recomp (stage 5: link). Do not edit; `recomp build` rewrites it.\n";
    s += "cmake_minimum_required(VERSION 3.25)\n";
    s += "project(" + title + " C CXX)\n";
    s += "set(RECOMP_ROOT \"" + slashes(recomp_root) + "\" CACHE PATH \"recomp checkout\")\n";
    s += "include(${RECOMP_ROOT}/cmake/game.cmake)\n";
    s += "recomp_game(" + title + " SOURCES\n";
    for (const std::string& tu : canonical_tus(tus)) s += "  " + tu + "\n";
    s += ")\n";
    return s;
}

LinkResult link(const emit::EmitResult& emitted, const Target& target, const LinkOptions& opts) {
    if (!emitted.ok) {
        LinkResult res;
        res.error = "link: emit failed, nothing to link: " + emitted.error;
        return res;
    }
    // EmitResult::tus lists what was written under <out_dir>/gen; accept absolute paths, paths
    // relative to out_dir and bare file names alike, and keep only C++ sources (manifest.json
    // rides along in the same list).
    std::error_code ec;
    const fs::path out_abs = fs::absolute(opts.out_dir, ec).lexically_normal();
    std::vector<std::string> tus;
    for (const fs::path& tu : emitted.tus) {
        if (tu.extension() != ".cpp") continue;
        // Emit joins out_dir (absolute or relative to the cwd) with gen/<file>; resolve that
        // against out_dir first, then accept an already out_dir-relative gen/<file>, else assume
        // a bare file name under gen/.
        fs::path rel = fs::absolute(tu, ec).lexically_normal().lexically_relative(out_abs);
        if (ec || rel.empty() || *rel.begin() == "..") {
            const fs::path norm = tu.lexically_normal();
            rel = (!tu.is_absolute() && norm.has_parent_path() && *norm.begin() == "gen") ? norm
                                                                                          : fs::path("gen") / tu.filename();
        }
        tus.push_back(slashes(rel));
    }
    return link_sources(tus, target, opts);
}

LinkResult link_sources(const std::vector<std::string>& tus, const Target& target, const LinkOptions& opts) {
    LinkResult res;
    std::error_code ec;

    if (opts.title.empty()) {
        res.error = "link: empty title";
        return res;
    }
    for (const char c : opts.title) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            res.error = "link: title '" + opts.title + "' must be [A-Za-z0-9_-]+ (it names the CMake target)";
            return res;
        }
    }
    if (!is_recomp_root(opts.recomp_root)) {
        res.error = "link: '" + slashes(opts.recomp_root) + "' is not a recomp checkout (no cmake/game.cmake)";
        return res;
    }
    if (!fs::is_regular_file(target.toolchain_file, ec)) {
        res.error = "link: toolchain file '" + slashes(target.toolchain_file) + "' not found";
        return res;
    }

    const fs::path root = fs::absolute(opts.recomp_root, ec);
    const fs::path out_dir = fs::absolute(opts.out_dir, ec);
    const fs::path build_dir =
        opts.build_dir.empty() ? out_dir / "build" / target.triple : fs::absolute(opts.build_dir, ec);
    const fs::path log = out_dir / ("link-" + target.triple + ".log");
    res.log_path = slashes(log);
    if (has_quote(root) || has_quote(out_dir) || has_quote(build_dir) || has_quote(target.toolchain_file)) {
        res.error = "link: paths must not contain double quotes";
        return res;
    }

    fs::create_directories(out_dir, ec);
    if (ec) {
        res.error = "link: cannot create " + slashes(out_dir) + ": " + ec.message();
        return res;
    }
    for (const std::string& tu : canonical_tus(tus)) {
        if (!fs::is_regular_file(out_dir / tu, ec)) {
            res.error = "link: translation unit '" + tu + "' is missing under " + slashes(out_dir);
            return res;
        }
    }
    if (!write_text(out_dir / "CMakeLists.txt", game_cmakelists(tus, root, opts.title))) {
        res.error = "link: cannot write " + slashes(out_dir / "CMakeLists.txt");
        return res;
    }
    fs::create_directories(build_dir, ec);
    if (ec) {
        res.error = "link: cannot create " + slashes(build_dir) + ": " + ec.message();
        return res;
    }

    std::string configure = "cmake -G Ninja -S " + quoted(slashes(out_dir)) + " -B " + quoted(slashes(build_dir)) +
                            " -DCMAKE_TOOLCHAIN_FILE=" + quoted(slashes(target.toolchain_file)) +
                            " -DCMAKE_BUILD_TYPE=Release -DRECOMP_ROOT=" + quoted(slashes(root));
    if (on_path("ccache")) configure += " -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache";
    if (run_logged(configure, log, false) != 0) {
        res.error = "link: cmake configure failed for " + target.triple + " (see " + res.log_path + ")\n" +
                    tail_lines(read_text(log), 30);
        return res;
    }
    const int jobs = std::clamp(opts.jobs, 1, 3);
    const std::string build = "ninja -j" + std::to_string(jobs) + " -C " + quoted(slashes(build_dir));
    if (run_logged(build, log, true) != 0) {
        res.error = "link: ninja failed for " + target.triple + " (see " + res.log_path + ")\n" +
                    tail_lines(read_text(log), 30);
        return res;
    }

    const std::string exe_name = opts.title + target.exe_suffix;
    const fs::path built = build_dir / exe_name;
    if (!fs::is_regular_file(built, ec)) {
        res.error = "link: build finished but " + slashes(built) + " does not exist";
        return res;
    }
    const fs::path dest_dir = out_dir / target.triple;
    fs::create_directories(dest_dir, ec);
    if (ec) {
        res.error = "link: cannot create " + slashes(dest_dir) + ": " + ec.message();
        return res;
    }
    const fs::path dest = dest_dir / exe_name;
    fs::copy_file(built, dest, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        res.error = "link: cannot copy " + slashes(built) + " to " + slashes(dest) + ": " + ec.message();
        return res;
    }
    res.ok = true;
    res.binary = dest;
    return res;
}

}  // namespace recomp::link
