// Stage 8 (package) unit tests: the dist/<triple>/<title>/ layout, the README's contents and
// idempotence. The binary is a stand-in file; running a packaged game is the e2e test's job.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <filesystem>
#include <string>

#include "ingest/ingest.h"
#include "link/link.h"
#include "package/package.h"

using namespace recomp;
using recomp::package::readme_text;
namespace pkg = recomp::package;

namespace {

namespace fs = std::filesystem;

bool write_file(const fs::path& path, const std::string& text) {
    std::FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

std::string read_file(const fs::path& path) {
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

const std::string kSha = "f59606a9eea990970be5baa0c504634c070ed43b122e336fa035693cceb63054";

Image fake_image() {
    Image img;
    img.title = "hello";
    img.entry = 0x00100000;
    img.source_path = "/work/tests/elf/bin/hello.elf";
    img.source_sha256 = kSha;
    return img;
}

}  // namespace

TEST_CASE("package: dist/<triple>/<title>/ holds the binary, README.md and data/.keep") {
    const fs::path dir = fs::temp_directory_path() / "recomp-package-test";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));
    const fs::path binary = dir / "hello";
    REQUIRE(write_file(binary, "#!/bin/sh\necho hello\n"));
    link::Target linux_t;
    REQUIRE(link::target_from_triple("x86_64-linux", "/work", linux_t));
    link::Target win_t;
    REQUIRE(link::target_from_triple("x86_64-windows", "/work", win_t));
    const Image img = fake_image();
    const std::string build_json = "{\n  \"title\": \"hello\",\n  \"coverage\": 1.000000\n}\n";

    std::string err;
    const fs::path out = pkg::package(binary, "hello", linux_t, dir / "dist", img, build_json, &err);
    REQUIRE_MESSAGE(!out.empty(), err);
    CHECK(out == dir / "dist" / "x86_64-linux" / "hello");
    CHECK(fs::is_regular_file(out / "hello"));
    CHECK(read_file(out / "hello") == "#!/bin/sh\necho hello\n");
    CHECK(fs::is_regular_file(out / "README.md"));
    CHECK(fs::is_regular_file(out / "data" / ".keep"));
    CHECK(fs::file_size(out / "data" / ".keep") == 0);

    const std::string readme = read_file(out / "README.md");
    CHECK(readme.find("# hello (x86_64-linux)") != std::string::npos);
    CHECK(readme.find(kSha) != std::string::npos);
    CHECK(readme.find("hello.elf") != std::string::npos);
    CHECK(readme.find("- target: `x86_64-linux`") != std::string::npos);
    CHECK(readme.find("- entry: `0x00100000`") != std::string::npos);
    CHECK(readme.find("hello [--headless] [--frames N] [--trace <file>] [--no-translate]") != std::string::npos);
    CHECK(readme.find("```json\n" + build_json + "```") != std::string::npos);
    CHECK(readme == readme_text("hello", linux_t, img, build_json));

    // Windows: the exe suffix follows the target; the README names it.
    const fs::path win_binary = dir / "hello.exe";
    REQUIRE(write_file(win_binary, "MZ"));
    const fs::path wout = pkg::package(win_binary, "hello", win_t, dir / "dist", img, build_json, &err);
    REQUIRE_MESSAGE(!wout.empty(), err);
    CHECK(wout == dir / "dist" / "x86_64-windows" / "hello");
    CHECK(read_file(wout / "hello.exe") == "MZ");
    CHECK(read_file(wout / "README.md").find("hello.exe [--headless]") != std::string::npos);
    CHECK(fs::is_regular_file(wout / "data" / ".keep"));
    // The Linux package is untouched by the Windows one.
    CHECK(read_file(out / "hello") == "#!/bin/sh\necho hello\n");
    fs::remove_all(dir);
}

TEST_CASE("package: idempotent, and a rebuilt binary replaces the packaged one") {
    const fs::path dir = fs::temp_directory_path() / "recomp-package-test-idem";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));
    const fs::path binary = dir / "hello";
    REQUIRE(write_file(binary, "v1"));
    link::Target t;
    REQUIRE(link::target_from_triple("x86_64-linux", "/work", t));
    const Image img = fake_image();

    std::string err;
    const fs::path first = pkg::package(binary, "hello", t, dir / "dist", img, "{}\n", &err);
    REQUIRE_MESSAGE(!first.empty(), err);
    const std::string readme1 = read_file(first / "README.md");
    const auto readme_mtime = fs::last_write_time(first / "README.md");

    const fs::path second = pkg::package(binary, "hello", t, dir / "dist", img, "{}\n", &err);
    REQUIRE_MESSAGE(!second.empty(), err);
    CHECK(second == first);
    CHECK(read_file(second / "README.md") == readme1);
    CHECK(fs::last_write_time(second / "README.md") == readme_mtime);  // unchanged text is not rewritten
    CHECK(read_file(second / "hello") == "v1");
    CHECK(fs::is_regular_file(second / "data" / ".keep"));

    // A new build of the same title overwrites the binary and the README's build.json block.
    REQUIRE(write_file(binary, "v2"));
    const fs::path third = pkg::package(binary, "hello", t, dir / "dist", img, "{\"rounds_run\": 2}\n", &err);
    REQUIRE_MESSAGE(!third.empty(), err);
    CHECK(third == first);
    CHECK(read_file(third / "hello") == "v2");
    CHECK(read_file(third / "README.md").find("{\"rounds_run\": 2}") != std::string::npos);

    // Failures: missing binary, empty title, empty triple. Each names the problem.
    CHECK(pkg::package(dir / "missing", "hello", t, dir / "dist", img, "{}", &err).empty());
    CHECK(err.find("does not exist") != std::string::npos);
    CHECK(pkg::package(binary, "", t, dir / "dist", img, "{}", &err).empty());
    CHECK(err.find("title") != std::string::npos);
    link::Target blank;
    CHECK(pkg::package(binary, "hello", blank, dir / "dist", img, "{}", &err).empty());
    CHECK(err.find("triple") != std::string::npos);
    fs::remove_all(dir);
}
