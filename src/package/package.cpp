// Stage 8: package. See package.h.
#include "package/package.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <system_error>

namespace recomp::package {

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

bool write_text(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

/// Writes `text` only when the file does not already hold exactly it, so a repeated package()
/// leaves mtimes alone (idempotent in the strictest sense).
bool write_text_if_changed(const fs::path& path, const std::string& text) {
    std::string current;
    if (read_text(path, current) && current == text) return true;
    return write_text(path, text);
}

void fail(std::string* error, const std::string& msg) {
    if (error) *error = msg;
}

std::string hex32(u32 v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08x", static_cast<unsigned>(v));
    return buf;
}

}  // namespace

std::string readme_text(const std::string& title, const link::Target& target, const Image& image,
                        const std::string& build_json_text) {
    const std::string exe = title + target.exe_suffix;
    std::string s;
    s += "# " + title + " (" + target.triple + ")\n\n";
    s += "Native build of `" + title + "` produced by recomp (platform: " + image.platform + ").\n\n";
    s += "- source: `" + fs::path(image.source_path).filename().string() + "`\n";
    s += "- source sha256: `" + image.source_sha256 + "`\n";
    s += "- target: `" + target.triple + "`\n";
    s += "- entry: `" + hex32(image.entry) + "`\n\n";
    s += "## Run\n\n";
    s += "```\n";
    s += exe + " [--headless] [--frames N] [--trace <file>] [--no-translate]\n";
    s += "```\n\n";
    s += "- `--headless`   no window (always the case at M0)\n";
    s += "- `--frames N`   stop cleanly (exit 0) at the N-th virtual VBLANK (59.94 Hz)\n";
    s += "- `--trace f`    write the profile trace (cycles, interpreter entries, indirect misses) to f\n";
    s += "- `--no-translate` run everything in the fallback interpreter\n\n";
    s += "Game data (extracted files or the disc image) lives in `data/`.\n\n";
    s += "## build.json\n\n";
    s += "```json\n";
    s += build_json_text;
    if (build_json_text.empty() || build_json_text.back() != '\n') s += "\n";
    s += "```\n";
    return s;
}

fs::path package(const fs::path& binary, const std::string& title, const link::Target& target, const fs::path& dist_root,
                 const Image& image, const std::string& build_json_text, std::string* error) {
    std::error_code ec;
    if (title.empty()) {
        fail(error, "package: empty title");
        return {};
    }
    if (target.triple.empty()) {
        fail(error, "package: empty target triple");
        return {};
    }
    if (!fs::is_regular_file(binary, ec)) {
        fail(error, "package: binary '" + slashes(binary) + "' does not exist");
        return {};
    }
    const fs::path dir = dist_root / target.triple / title;
    fs::create_directories(dir / "data", ec);
    if (ec) {
        fail(error, "package: cannot create " + slashes(dir / "data") + ": " + ec.message());
        return {};
    }
    const fs::path dest = dir / (title + target.exe_suffix);
    if (!fs::equivalent(binary, dest, ec)) {
        fs::copy_file(binary, dest, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            fail(error, "package: cannot copy " + slashes(binary) + " to " + slashes(dest) + ": " + ec.message());
            return {};
        }
    }
    if (!write_text_if_changed(dir / "README.md", readme_text(title, target, image, build_json_text))) {
        fail(error, "package: cannot write " + slashes(dir / "README.md"));
        return {};
    }
    if (!write_text_if_changed(dir / "data" / ".keep", "")) {
        fail(error, "package: cannot write " + slashes(dir / "data" / ".keep"));
        return {};
    }
    return dir;
}

}  // namespace recomp::package
