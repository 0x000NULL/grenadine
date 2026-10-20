// M2.6: the samples runner's spec parser and sample discovery (src/verify/samples.h), plus the
// committed specs themselves: every sample ELF under tests/elf/bin/samples has a .run that parses
// and names only runtime options.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstdio>
#include <filesystem>
#include <string>

#include "support/paths.h"
#include "verify/samples.h"

using namespace recomp::verify::samples;
namespace fs = std::filesystem;

namespace {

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
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

}  // namespace

TEST_CASE("samples: parse_spec reads frames, host, pad and audio, ignores comments, rejects anything else") {
    Spec s;
    std::string err;
    REQUIRE(parse_spec("# a comment\nframes = 600   # trailing\n\nhost = host\n", "/base", s, err));
    CHECK(s.frames == 600);
    CHECK(s.host == fs::path("/base/host").lexically_normal());

    CHECK(s.pad.empty());
    REQUIRE(parse_spec("pad = padx.pad\n", "/base", s, err));  // M4.1: the pad script
    CHECK(s.pad == fs::path("/base/padx.pad").lexically_normal());

    REQUIRE(parse_spec("", "/base", s, err));
    CHECK(s.frames == 0);
    CHECK(s.host.empty());
    CHECK(s.pad.empty());
    CHECK_FALSE(parse_spec("pad =\n", "/base", s, err));
    CHECK_FALSE(s.audio_wav);
    REQUIRE(parse_spec("audio = wav\n", "/base", s, err));  // M4.2: --audio-wav per run
    CHECK(s.audio_wav);
    CHECK_FALSE(parse_spec("audio = on\n", "/base", s, err));

    REQUIRE(parse_spec("frames=3\r\n", "/base", s, err));  // CRLF tolerated
    CHECK(s.frames == 3);

    CHECK_FALSE(parse_spec("frames = ten\n", "/base", s, err));
    CHECK(err.find("line 1") != std::string::npos);
    CHECK_FALSE(parse_spec("frames = -1\n", "/base", s, err));
    CHECK_FALSE(parse_spec("frames\n", "/base", s, err));
    CHECK_FALSE(parse_spec("\nhost =\n", "/base", s, err));
    CHECK(err.find("line 2") != std::string::npos);
    // Only runtime options: anything that would configure the recompiler per game is unknown.
    CHECK_FALSE(parse_spec("functions = 0x100000\n", "/base", s, err));
    CHECK(err.find("unknown key 'functions'") != std::string::npos);
}

TEST_CASE("samples: find_samples takes <name>.elf with a sibling .run, sorted, with the .expected when present") {
    const fs::path dir = fs::temp_directory_path() / "recomp-samples-find";
    fs::remove_all(dir);
    REQUIRE(fs::create_directories(dir));
    REQUIRE(write_file(dir / "b.elf", "x"));
    REQUIRE(write_file(dir / "b.run", "frames = 1\n"));
    REQUIRE(write_file(dir / "a.elf", "x"));
    REQUIRE(write_file(dir / "a.run", ""));
    REQUIRE(write_file(dir / "a.expected", "hi\n"));
    REQUIRE(write_file(dir / "c.elf", "x"));  // no spec: not a sample
    const auto found = find_samples(dir);
    REQUIRE(found.size() == 2);
    CHECK(found[0].name == "a");
    CHECK(found[0].expected == dir / "a.expected");
    CHECK(found[1].name == "b");
    CHECK(found[1].expected.empty());
    fs::remove_all(dir);
}

TEST_CASE("samples: every committed sample ELF has a spec that parses") {
    const fs::path dir = RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "samples";
    size_t elves = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().extension() == ".elf") ++elves;
    }
    const auto found = find_samples(dir);
    CHECK(found.size() == elves);
    for (const Sample& s : found) {
        Spec spec;
        std::string err;
        const bool ok = parse_spec(read_file(s.spec_file), dir, spec, err);
        const std::string msg = s.name + ": " + err;
        CHECK_MESSAGE(ok, msg);
        if (!spec.host.empty()) CHECK_MESSAGE(fs::is_directory(spec.host), s.name);
    }
}
