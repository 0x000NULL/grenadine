// Stage 5: link. Turns the emitted translation units (stage 4) into a native game binary for one
// target triple by generating `<out_dir>/CMakeLists.txt` around cmake/game.cmake and driving
// cmake + ninja with the triple's toolchain file (cmake/toolchain-<triple>.cmake). The result is
// copied to `<out_dir>/<triple>/<title><exe_suffix>`.
//
// This stage never invokes a compiler itself: cmake and ninja are the only child processes, so the
// same code path serves the native Linux build and the mingw-w64 Windows cross build.
//
// No exceptions: every entry point returns a result whose `error` explains a failure.
#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace recomp::emit {
struct EmitResult;
}

namespace recomp::link {

/// One supported `--target` triple: its toolchain file (relative to the recomp root at
/// construction) and the executable suffix the toolchain produces.
struct Target {
    std::string triple;
    std::filesystem::path toolchain_file;
    std::string exe_suffix;
};

/// Fills `out` for a known triple (x86_64-linux, x86_64-windows); false for anything else.
bool target_from_triple(std::string_view triple, const std::filesystem::path& recomp_root, Target& out);

/// Every triple target_from_triple accepts, in a fixed order (for usage text).
const std::vector<std::string>& known_triples();

struct LinkOptions {
    /// The recomp checkout (holds cmake/game.cmake, runtime/, platforms/).
    std::filesystem::path recomp_root;
    /// out/<title>: where stage 4 wrote gen/ and where CMakeLists.txt, the log and the final
    /// binary go.
    std::filesystem::path out_dir;
    /// Where cmake configures and ninja builds. Empty = `<out_dir>/build/<triple>`. The CLI keeps
    /// this on the build volume (`<root>/build/out/<title>/<triple>`) when out_dir is on the bind
    /// mount so object files never cross it.
    std::filesystem::path build_dir;
    std::string title;
    /// Parallelism handed to ninja. Capped by the caller; the build VM is shared (CONTRIBUTING.md).
    int jobs = 3;
};

struct LinkResult {
    bool ok = false;
    std::string error;
    /// `<out_dir>/<triple>/<title><exe_suffix>` on success.
    std::filesystem::path binary;
    /// `<out_dir>/link-<triple>.log`: the full cmake + ninja output.
    std::string log_path;
};

/// Links the translation units of `emitted` (its `tus` plus gen/dispatch_table.cpp and
/// gen/image.cpp, deduplicated, sorted) for `target`. Fails without running anything when
/// `emitted.ok` is false.
LinkResult link(const emit::EmitResult& emitted, const Target& target, const LinkOptions& opts);

/// The same for an explicit list of translation units, each a path relative to `opts.out_dir`
/// (e.g. "gen/fn_00100000.cpp"). `tus` is deduplicated and sorted so the generated project is
/// deterministic. gen/dispatch_table.cpp and gen/image.cpp are always added.
LinkResult link_sources(const std::vector<std::string>& tus, const Target& target, const LinkOptions& opts);

/// The text of the generated `<out_dir>/CMakeLists.txt` for `tus` (already relative to out_dir;
/// this function sorts and deduplicates them and adds the two fixed TUs). Pure: no I/O, so the
/// unit test can check determinism. `recomp_root` is rendered with forward slashes.
std::string game_cmakelists(const std::vector<std::string>& tus, const std::filesystem::path& recomp_root,
                            const std::string& title);

/// The recomp checkout this executable belongs to: walks up from the running executable's
/// directory (/proc/self/exe on Linux, GetModuleFileName on Windows) to the first directory that
/// contains cmake/game.cmake; then tries the RECOMP_ROOT environment variable, then the current
/// directory and its parents. Returns an empty path when nothing qualifies.
std::filesystem::path find_recomp_root();

/// True when `dir` holds cmake/game.cmake (the marker find_recomp_root looks for).
bool is_recomp_root(const std::filesystem::path& dir);

}  // namespace recomp::link
