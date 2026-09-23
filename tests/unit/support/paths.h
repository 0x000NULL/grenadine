// Locates the source tree from the tests without any CMake help: this header lives at
// <repo>/tests/unit/support/paths.h, so the repo root is three directories up from __FILE__.
#pragma once
#include <filesystem>

namespace recomp::test {

inline std::filesystem::path source_dir() {
    return std::filesystem::absolute(std::filesystem::path(__FILE__)).parent_path().parent_path().parent_path().parent_path();
}

}  // namespace recomp::test

/// The repository root as a std::filesystem::path.
#define RECOMP_SOURCE_DIR (::recomp::test::source_dir())
