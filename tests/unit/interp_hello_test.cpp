// THE acceptance test for the fallback interpreter (STATUS.md task 9): hello.elf, ingested by
// stage 1 and loaded into a fresh Ctx, runs to its debug-port exit entirely in the interpreter
// and must print byte-for-byte what tests/elf/bin/hello.expected holds.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "ingest/ingest.h"
#include "ps2/interp.h"
#include "ps2/mmio.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/mem.h"
#include "support/paths.h"

using namespace recomp;
using namespace recomp::rt;

namespace {

std::string g_sio;
void capture_sink(const char* bytes, std::size_t len) { g_sio.append(bytes, len); }

std::string read_file(const std::filesystem::path& path) {
    std::string out;
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return out;
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

/// Copies every PT_LOAD segment into guest RAM, zero-filling the memsz - filesz tail (bss).
void load_image(Ctx* ctx, const Image& img) {
    for (const Segment& seg : img.segments) {
        const u32 phys = seg.vaddr & kPhysMask;
        REQUIRE(phys + seg.memsz <= kRamSize);
        REQUIRE(seg.bytes.size() == seg.filesz);
        if (seg.filesz) std::memcpy(ctx->ram + phys, seg.bytes.data(), seg.filesz);
        if (seg.memsz > seg.filesz) std::memset(ctx->ram + phys + seg.filesz, 0, seg.memsz - seg.filesz);
    }
}

struct Guest {
    Ctx* ctx = ctx_create();
    Guest() {
        g_sio.clear();
        ps2::mmio_set_sio_sink(capture_sink);
    }
    ~Guest() {
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

}  // namespace

TEST_CASE("interp: hello.elf runs to exit 0 in the interpreter and prints hello.expected") {
    const auto elf_path = RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello.elf";
    const auto expected_path = RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello.expected";
    REQUIRE_MESSAGE(std::filesystem::exists(elf_path), elf_path.string());
    REQUIRE_MESSAGE(std::filesystem::exists(expected_path), expected_path.string());
    const std::string expected = read_file(expected_path);
    REQUIRE_FALSE(expected.empty());

    const IngestResult r = ingest(elf_path);
    REQUIRE_MESSAGE(r.ok, r.error);
    const Image& img = r.image;
    REQUIRE(img.entry == 0x00100000u);

    Guest g;
    load_image(g.ctx, img);
    g.ctx->pc = img.entry;
    g.ctx->gpr[29].d[0] = 0x02000000u - 16;  // top of RAM; crt0 sets its own stack anyway

    const EntryTable empty{nullptr, 0};
    ps2::interp_run_until_known(g.ctx, empty, false);
    ps2::mmio_flush(g.ctx);

    CHECK(g.ctx->exited);
    CHECK(g.ctx->exit_code == 0);
    CHECK(g_sio == expected);
    CHECK(g.ctx->cycles > 0);
    CHECK(g.ctx->gpr[0].d[0] == 0);
    CHECK(g.ctx->gpr[0].d[1] == 0);
}

TEST_CASE("interp: hello_sym.elf (unstripped twin) produces the same output through dispatch::run") {
    // Same program through the runtime dispatch loop with translation off, as `--no-translate`
    // will run it: exercises interp_run_until_known's contract with rt::run and the trace.
    const auto elf_path = RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello_sym.elf";
    const auto expected_path = RECOMP_SOURCE_DIR / "tests" / "elf" / "bin" / "hello.expected";
    REQUIRE(std::filesystem::exists(elf_path));
    const std::string expected = read_file(expected_path);

    const IngestResult r = ingest(elf_path);
    REQUIRE_MESSAGE(r.ok, r.error);

    Guest g;
    load_image(g.ctx, r.image);
    g.ctx->pc = r.image.entry;
    g.ctx->gpr[29].d[0] = 0x02000000u - 16;

    const EntryTable empty{nullptr, 0};
    const int rc = run(g.ctx, empty, false);
    CHECK(rc == 0);
    CHECK(g_sio == expected);
}
