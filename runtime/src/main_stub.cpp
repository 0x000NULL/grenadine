// main() for generated games. Excluded from the recomp_runtime library (runtime/CMakeLists.txt)
// and compiled into each game by cmake/game.cmake next to the emitted code, which provides
// g_recomp_image and g_recomp_entries.
//
// Options: --headless (accepted), --frames N (stop cleanly, exit 0 with stdout flushed, at the
// N-th virtual VBLANK start: cycle ceil(N * 24600576 / 5), ps2/clock.h; M2.2), --trace <path>,
// --dump-dir <dir> (M3.4: at the first safe point after the N-th VBLANK start - the instant
// `--frames N` stops at and the state hash records - writes <dir>/frame_NNNN.png, the display
// circuits' picture at 640x448 (ps2/gs/display.h), N 1-based, printed %04llu; per
// docs/oracle.md it corresponds to Play!'s frame N+1; the directory is created if missing),
// --dump-frames a,b,c (only those frame numbers; needs --dump-dir; default: every frame),
// --no-translate (run everything in the interpreter),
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
// --pad-script <file> (M4.1): the guest's pad input, scripted per frame (platforms/ps2, ps2/iop/pad.h;
// format docs/pad-script.md); a malformed file is reported and the binary exits 2 before the guest
// starts. The script's bytes enter the state hash. Without a script and without --deterministic
// the platform's live host input is used where it exists (Windows: XInput + keyboard); a
// deterministic run without a script has no input at all (nothing pressed, sticks centred).
// --audio-wav <file> (M4.2): the guest's audio output (ps2sdk audsrv, platforms/ps2
// ps2/iop/audio.h: 48000 Hz 16-bit stereo, drained on the virtual clock) is also written there as
// a WAV file; its bytes are a pure function of the guest and the virtual clock. Without
// --deterministic the platform's live output plays it too where it exists (Windows: waveOut),
// which paces the run to the audio device. At exit "recomp: audio: ..." on stderr reports the
// periods played and the underrun count whenever the guest used audsrv.
// --mc-dir <dir> (M4.3): the memory cards (platforms/ps2, ps2/iop/memcard.h): port 0 is
// <dir>/mc0/ (created at the guest's first access), port 1 is <dir>/mc1/ while that folder
// exists. Default `<dir of this executable>/memcard`, so a zip-and-run game saves beside itself;
// the working directory is never used. Under --deterministic the card's tree enters the state hash.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "ps2/events.h"
#include "ps2/gs/display.h"
#include "ps2/iop/audio.h"
#include "ps2/iop/fileio.h"
#include "ps2/iop/memcard.h"
#include "ps2/iop/pad.h"
#include "ps2/mmio.h"
#include "recomp/abi.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/image.h"
#include "recomp/mem.h"
#include "recomp/png.h"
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
                 "[--dump-frames a,b,c] [--host-dir <dir>] [--no-translate] [--deterministic] [--hash-out <path>]\n"
                 "       [--pad-script <file>] [--audio-wav <file>] [--mc-dir <dir>]\n",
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

/// `--dump-dir`: the display hook (ps2/events.h) writes one PNG per selected VBLANK start.
struct FrameDump {
    std::filesystem::path dir;
    std::vector<unsigned long long> only;  // sorted; empty = every frame
    bool failed = false;
};

void dump_frames(Ctx*, recomp::u64 first, recomp::u64 last, void* user) {
    FrameDump& d = *static_cast<FrameDump*>(user);
    bool have = false;
    ps2::gs::Image img;
    for (recomp::u64 k = first; k <= last; ++k) {
        if (!d.only.empty() && !std::binary_search(d.only.begin(), d.only.end(), static_cast<unsigned long long>(k)))
            continue;
        if (!have) {  // an idle jump over several fields shows the same picture in each
            img = ps2::gs::display_frame();
            have = true;
        }
        char name[40];
        std::snprintf(name, sizeof name, "frame_%04llu.png", static_cast<unsigned long long>(k));
        const std::string path = (d.dir / name).string();
        if (!png_write_rgb(path, img.width, img.height, img.rgb.data()) && !d.failed) {
            d.failed = true;
            std::fprintf(stderr, "recomp: could not write %s\n", path.c_str());
        }
    }
}

/// "a,b,c" -> sorted positive integers. False on anything else.
bool parse_frame_list(const char* s, std::vector<unsigned long long>& out) {
    out.clear();
    while (*s) {
        if (*s < '0' || *s > '9') return false;
        char* end = nullptr;
        const unsigned long long n = std::strtoull(s, &end, 10);
        if (!end || end == s || n == 0) return false;
        out.push_back(n);
        s = end;
        if (*s == ',') {
            ++s;
            if (!*s) return false;
        } else if (*s) {
            return false;
        }
    }
    std::sort(out.begin(), out.end());
    return !out.empty();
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
    const char* dump_dir = nullptr;
    const char* dump_frames_arg = nullptr;
    const char* pad_script = nullptr;
    const char* audio_wav = nullptr;
    const char* mc_dir = nullptr;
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
                   std::strcmp(a, "--hash-out") == 0 || std::strcmp(a, "--dump-frames") == 0 ||
                   std::strcmp(a, "--pad-script") == 0 || std::strcmp(a, "--audio-wav") == 0 ||
                   std::strcmp(a, "--mc-dir") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "recomp: %s needs an argument\n", a);
                usage(argv[0]);
                return 2;
            }
            const char* value = argv[++i];
            if (std::strcmp(a, "--trace") == 0) trace_path = value;
            if (std::strcmp(a, "--host-dir") == 0) host_dir = value;
            if (std::strcmp(a, "--hash-out") == 0) hash_out = value;
            if (std::strcmp(a, "--hash-out") == 0 || std::strcmp(a, "--dump-frames") == 0) deterministic = true;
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
            if (std::strcmp(a, "--dump-dir") == 0) dump_dir = value;
            if (std::strcmp(a, "--dump-frames") == 0) dump_frames_arg = value;
            if (std::strcmp(a, "--pad-script") == 0) pad_script = value;
            if (std::strcmp(a, "--audio-wav") == 0) audio_wav = value;
            if (std::strcmp(a, "--mc-dir") == 0) mc_dir = value;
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

    // Nothing is created here: the card folders appear when the guest first touches a card.
    ps2::iop::mc::set_root(mc_dir ? std::filesystem::path(mc_dir) : exe_dir(argv[0]) / "memcard");

    if (pad_script) {
        std::string error;
        if (!ps2::iop::pad::load_script_file(pad_script, error)) {
            std::fprintf(stderr, "recomp: --pad-script: %s\n", error.c_str());
            return 2;
        }
    } else if (!deterministic) {
        ps2::iop::pad::enable_live_input();
    }

    if (audio_wav) {
        std::string error;
        if (!ps2::iop::audio::set_wav_path(audio_wav, error)) {
            std::fprintf(stderr, "recomp: --audio-wav: %s\n", error.c_str());
            return 2;
        }
    }
    if (!deterministic) ps2::iop::audio::enable_live_output();

    FrameDump dump;
    if (dump_frames_arg && !dump_dir) {
        std::fprintf(stderr, "recomp: --dump-frames needs --dump-dir\n");
        return 2;
    }
    if (dump_frames_arg && !parse_frame_list(dump_frames_arg, dump.only)) {
        std::fprintf(stderr, "recomp: --dump-frames needs positive integers separated by commas, got '%s'\n",
                     dump_frames_arg);
        return 2;
    }
    if (dump_dir) {
        dump.dir = std::filesystem::path(dump_dir);
        std::error_code ec;
        std::filesystem::create_directories(dump.dir, ec);
        if (!std::filesystem::is_directory(dump.dir, ec)) {
            std::fprintf(stderr, "recomp: --dump-dir: cannot create directory %s\n", dump_dir);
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

    StateRecorder recorder(translate ? "translated" : "interp");
    if (dump_dir) ps2::events_set_display_hook(dump_frames, &dump);
    if (deterministic) recorder.attach();

    const int exit_code = run(ctx, g_recomp_entries, translate);
    ps2::mmio_flush(ctx);
    std::fflush(stdout);
    ps2::iop::audio::finish();

    int rc = exit_code;
    if (dump_dir) {
        ps2::events_set_display_hook(nullptr, nullptr);
        if (dump.failed && rc == 0) rc = 3;
    }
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
