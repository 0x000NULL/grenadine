// Stage 8: package. Lays out the zip-and-run distribution of one built title:
//
//   <dist_root>/<triple>/<title>/
//     <title><exe_suffix>   the linked binary (stage 5)
//     README.md             title, source sha256, target, how to run, build.json verbatim
//     data/.keep            game data (extracted files or the image) lands here at M4
//
// Idempotent: packaging the same build twice overwrites the same files with the same bytes.
//
// No exceptions: failure returns an empty path and, when asked, an explanation.
#pragma once
#include <filesystem>
#include <string>

#include "ingest/ingest.h"
#include "link/link.h"

namespace recomp::package {

/// Copies `binary` into `<dist_root>/<target.triple>/<title>/` next to README.md and
/// data/.keep, and returns that directory; empty on failure (`error`, when given, says why).
/// `build_json_text` is embedded in the README verbatim.
std::filesystem::path package(const std::filesystem::path& binary, const std::string& title, const link::Target& target,
                              const std::filesystem::path& dist_root, const Image& image,
                              const std::string& build_json_text, std::string* error = nullptr);

/// The README text package() writes. Pure, for the unit test.
std::string readme_text(const std::string& title, const link::Target& target, const Image& image,
                        const std::string& build_json_text);

}  // namespace recomp::package
