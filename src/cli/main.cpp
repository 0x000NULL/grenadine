// recomp command-line driver. `recomp build` runs every stage; the per-stage subcommands exist
// so a single stage can be exercised and its artifact inspected.
#include <cstdio>
#include <cstring>

#include "common/version.h"
#include "ingest/ingest.h"

namespace {

// `recomp ingest <file>`: stage 1 alone, image JSON on stdout.
int cmd_ingest(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: recomp ingest <rom|elf>\n");
        return 2;
    }
    const recomp::IngestResult r = recomp::ingest(argv[2]);
    if (!r.ok) {
        std::fprintf(stderr, "recomp: %s\n", r.error.c_str());
        return 1;
    }
    std::fputs(recomp::image_to_json(r.image).c_str(), stdout);
    return 0;
}

int usage(std::FILE* to) {
    std::fprintf(to,
                 "%s\n"
                 "usage: recomp build <rom|elf> --platform ps2 --target <triple> [--out out/]\n"
                 "                    [--rounds 5] [--no-translate] [--strict]\n"
                 "       recomp ingest|discover|lift|emit|link|profile|verify|package ...\n"
                 "targets: x86_64-linux, x86_64-windows\n",
                 recomp::version_string());
    return to == stdout ? 0 : 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage(stderr);
    const char* cmd = argv[1];
    if (std::strcmp(cmd, "--help") == 0 || std::strcmp(cmd, "-h") == 0 || std::strcmp(cmd, "help") == 0) {
        return usage(stdout);
    }
    if (std::strcmp(cmd, "--version") == 0) {
        std::printf("%s\n", recomp::version_string());
        return 0;
    }
    if (std::strcmp(cmd, "ingest") == 0) return cmd_ingest(argc, argv);
    std::fprintf(stderr, "recomp: subcommand '%s' is not implemented yet\n", cmd);
    return 2;
}
