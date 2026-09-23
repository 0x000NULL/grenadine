// main() for generated games. Excluded from the recomp_runtime library (runtime/CMakeLists.txt)
// and compiled into each game by cmake/game.cmake next to the emitted code, which provides
// g_recomp_image and g_recomp_entries.
//
// Options: --headless (accepted), --frames N (stop cleanly, exit 0 with stdout flushed, at the
// N-th virtual VBLANK start: cycle ceil(N * 24600576 / 5), ps2/clock.h; M2.2), --trace <path>,
// --dump-dir <dir> (accepted, ignored at M0), --no-translate (run everything in the interpreter).
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ps2/events.h"
#include "ps2/mmio.h"
#include "recomp/abi.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/image.h"
#include "recomp/mem.h"
#include "recomp/trace.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace recomp::rt;

namespace {

/// Initial stack pointer: top of main RAM, 16 bytes down so sq/lq at $sp stay in bounds.
constexpr recomp::u32 kInitialSp = 0x02000000u - 16;

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [--headless] [--frames N] [--trace <path>] [--dump-dir <dir>] "
                 "[--no-translate]\n",
                 argv0);
}

void load_image(Ctx* ctx, const EmbeddedImage& image) {
    for (recomp::u32 s = 0; s < image.segment_count; ++s) {
        const EmbeddedSegment& seg = image.segments[s];
        recomp::u32 i = 0;
        for (; i < seg.filesz; ++i) mem_write8(ctx, seg.vaddr + i, seg.bytes[i]);
        for (; i < seg.memsz; ++i) mem_write8(ctx, seg.vaddr + i, 0);
    }
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // Binary stdout/stderr so "\n" is never expanded to "\r\n"; byte-diffs against .expected.
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif

    const char* trace_path = nullptr;
    bool translate = true;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--headless") == 0) {
            // Always headless at M0.
        } else if (std::strcmp(a, "--no-translate") == 0) {
            translate = false;
        } else if (std::strcmp(a, "--frames") == 0 || std::strcmp(a, "--dump-dir") == 0 ||
                   std::strcmp(a, "--trace") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "recomp: %s needs an argument\n", a);
                usage(argv[0]);
                return 2;
            }
            const char* value = argv[++i];
            if (std::strcmp(a, "--trace") == 0) trace_path = value;
            if (std::strcmp(a, "--frames") == 0) {
                char* end = nullptr;
                const unsigned long long n = std::strtoull(value, &end, 10);
                if (!end || *end != '\0' || value[0] < '0' || value[0] > '9' || n == 0) {
                    std::fprintf(stderr, "recomp: --frames needs a positive integer, got '%s'\n", value);
                    usage(argv[0]);
                    return 2;
                }
                ps2::events_set_frame_limit(n);
            }
            // --dump-dir: accepted and ignored until there is something to dump (M3).
        } else {
            std::fprintf(stderr, "recomp: unknown option %s\n", a);
            usage(argv[0]);
            return 2;
        }
    }

    const EmbeddedImage& image = g_recomp_image;
    if (image.abi_version != kAbiVersion) {
        std::fprintf(stderr, "recomp: image ABI version %u does not match runtime ABI version %u\n",
                     image.abi_version, kAbiVersion);
        return 3;
    }

    Ctx* ctx = ctx_create();
    if (!ctx) {
        std::fprintf(stderr, "recomp: out of memory allocating guest context\n");
        return 3;
    }
    Trace trace;
    if (trace_path) ctx->trace = &trace;

    load_image(ctx, image);
    ctx->pc = image.entry;
    ctx->gpr[29].d[0] = kInitialSp;

    const int exit_code = run(ctx, g_recomp_entries, translate);
    ps2::mmio_flush(ctx);
    std::fflush(stdout);

    int rc = exit_code;
    if (trace_path && !trace_write_json(trace, trace_path)) {
        std::fprintf(stderr, "recomp: could not write trace to %s\n", trace_path);
        if (rc == 0) rc = 3;
    }
    ctx->trace = nullptr;
    ctx_destroy(ctx);
    std::fflush(stderr);
    return rc;
}
