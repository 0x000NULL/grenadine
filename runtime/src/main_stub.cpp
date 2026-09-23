// main() for generated games. Excluded from the recomp_runtime library (runtime/CMakeLists.txt)
// and compiled into each game by cmake/game.cmake next to the emitted code, which provides
// g_recomp_image and g_recomp_entries.
//
// Options: --headless (accepted), --frames N (stop cleanly, exit 0 with stdout flushed, at the
// N-th virtual VBLANK start: cycle ceil(N * 24600576 / 5), ps2/clock.h; M2.2), --trace <path>,
// --dump-dir <dir> (accepted, ignored at M0), --no-translate (run everything in the interpreter),
// --host-dir <dir> (the directory the guest's `host:` / `host0:` device maps to; M2.4,
// ps2/iop/fileio.h). Default host root: `<dir of this executable>/data` when that directory
// exists (the layout `recomp build` packages into dist/<triple>/<title>/, src/package), else the
// directory of this executable. The working directory is never used, so a game finds the same
// files wherever it is started from.
// --deterministic (M2.5): the run is a pure function of the binary, its options and the host:
// directory contents. Nothing in the runtime reads a host clock, a random source or the
// environment (the M2.5 audit, DECISIONS.md #26), the virtual clock gives every frame a fixed
// cycle budget, and there is no vsync pacing to switch off yet; the flag records the promise,
// turns the state hash on and prints the final SHA-256s to stderr. --hash-out <path> (implies
// --deterministic) also writes hash.json there: per-frame and final hashes, recomp/state_hash.h.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include "ps2/events.h"
#include "ps2/iop/fileio.h"
#include "ps2/mmio.h"
#include "recomp/abi.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/image.h"
#include "recomp/mem.h"
#include "recomp/state_hash.h"
#include "recomp/trace.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace recomp::rt;

namespace {

/// Initial stack pointer: top of main RAM, 16 bytes down so sq/lq at $sp stay in bounds.
constexpr recomp::u32 kInitialSp = 0x02000000u - 16;

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [--headless] [--frames N] [--trace <path>] [--dump-dir <dir>] "
                 "[--host-dir <dir>] [--no-translate] [--deterministic] [--hash-out <path>]\n",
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

/// The directory holding this executable: GetModuleFileNameW on Windows, /proc/self/exe on
/// Linux, else argv[0] made absolute.
std::filesystem::path exe_dir(const char* argv0) {
    namespace fs = std::filesystem;
    std::error_code ec;
#ifdef _WIN32
    wchar_t buf[32768];
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof buf / sizeof buf[0]));
    if (n > 0 && n < sizeof buf / sizeof buf[0]) return fs::path(std::wstring(buf, n)).parent_path();
#else
    const fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec && !self.empty()) return self.parent_path();
#endif
    const fs::path abs = fs::absolute(fs::path(argv0 ? argv0 : ""), ec);
    return ec ? fs::path() : abs.parent_path();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // Binary stdout/stderr so "\n" is never expanded to "\r\n"; byte-diffs against .expected.
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif

    const char* trace_path = nullptr;
    const char* host_dir = nullptr;
    const char* hash_out = nullptr;
    bool deterministic = false;
    bool translate = true;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--headless") == 0) {
            // Always headless at M0.
        } else if (std::strcmp(a, "--no-translate") == 0) {
            translate = false;
        } else if (std::strcmp(a, "--deterministic") == 0) {
            deterministic = true;
        } else if (std::strcmp(a, "--frames") == 0 || std::strcmp(a, "--dump-dir") == 0 ||
                   std::strcmp(a, "--trace") == 0 || std::strcmp(a, "--host-dir") == 0 ||
                   std::strcmp(a, "--hash-out") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "recomp: %s needs an argument\n", a);
                usage(argv[0]);
                return 2;
            }
            const char* value = argv[++i];
            if (std::strcmp(a, "--trace") == 0) trace_path = value;
            if (std::strcmp(a, "--host-dir") == 0) host_dir = value;
            if (std::strcmp(a, "--hash-out") == 0) {
                hash_out = value;
                deterministic = true;
            }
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

    {
        std::string error;
        if (host_dir) {
            if (!ps2::iop::fileio::set_host_root(std::filesystem::path(host_dir), &error)) {
                std::fprintf(stderr, "recomp: --host-dir: %s\n", error.c_str());
                return 2;
            }
        } else {
            const std::filesystem::path dir = exe_dir(argv[0]);
            std::error_code ec;
            const std::filesystem::path data = dir / "data";
            const std::filesystem::path root = std::filesystem::is_directory(data, ec) ? data : dir;
            if (!ps2::iop::fileio::set_host_root(root, &error))
                std::fprintf(stderr, "recomp: no host: directory (%s); host: paths fail with -ENODEV\n", error.c_str());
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

    StateRecorder recorder(translate ? "translated" : "interp");
    if (deterministic) recorder.attach();

    const int exit_code = run(ctx, g_recomp_entries, translate);
    ps2::mmio_flush(ctx);
    std::fflush(stdout);

    int rc = exit_code;
    if (deterministic) {
        recorder.finish(ctx);
        recorder.detach();
        std::fprintf(stderr, "recomp: deterministic: %llu frame records, final state sha256 %s, stdout sha256 %s\n",
                     static_cast<unsigned long long>(recorder.frames().size()), recorder.final_state_sha256().c_str(),
                     recorder.final_stdout_sha256().c_str());
        if (hash_out && !recorder.write_json(hash_out)) {
            std::fprintf(stderr, "recomp: could not write hash to %s\n", hash_out);
            if (rc == 0) rc = 3;
        }
    }
    if (trace_path && !trace_write_json(trace, trace_path)) {
        std::fprintf(stderr, "recomp: could not write trace to %s\n", trace_path);
        if (rc == 0) rc = 3;
    }
    ctx->trace = nullptr;
    ctx_destroy(ctx);
    std::fflush(stderr);
    return rc;
}
