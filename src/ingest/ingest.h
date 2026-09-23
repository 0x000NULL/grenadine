// Stage 1: ingest. Turns an input file into an Image: the loaded segments, the entry point and
// the symbol table if the file carries one. M0 accepts a bare EE boot ELF only; ISO/CHD +
// SYSTEM.CNF (src/ingest/disc, built with -DRECOMP_DISC=ON) plugs in here at M4.
//
// No exceptions: every entry point returns an IngestResult whose `error` explains a failure.
#pragma once
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace recomp {

/// One PT_LOAD segment. `bytes` holds the file-backed part (bytes.size() == filesz); the
/// `memsz - filesz` tail is implicit zero (bss). `flags` are the ELF p_flags (PF_X=1, PF_W=2,
/// PF_R=4).
struct Segment {
    u32 vaddr = 0;
    u32 memsz = 0;
    u32 filesz = 0;
    u32 flags = 0;
    std::vector<u8> bytes;
};

/// One defined, named symbol. `func` is true for STT_FUNC entries.
struct Symbol {
    std::string name;
    u32 addr = 0;
    u32 size = 0;
    bool func = false;
};

/// The stage-1 artifact. `symtab` is sorted by (addr, name) and empty for stripped inputs.
struct Image {
    std::string platform = "ps2";
    std::string title;
    u32 entry = 0;
    std::vector<Segment> segments;
    std::vector<Symbol> symtab;
    std::string source_path;
    std::string source_sha256;
};

struct IngestResult {
    bool ok = false;
    std::string error;
    Image image;
};

/// Reads `path` and ingests it. `title` is the file stem ("hello" for hello.elf).
IngestResult ingest(const std::filesystem::path& path);

/// Ingests an in-memory ELF. `name_for_title` names the input in error messages and, with any
/// extension stripped, becomes the title.
IngestResult ingest_elf_bytes(std::span<const u8> bytes, std::string_view name_for_title);

/// Deterministic JSON rendering of an Image (no segment bytes, no host path): segments in file
/// order with vaddr/memsz/filesz/flags as hex strings, symbols as name/addr/size/func.
std::string image_to_json(const Image& image);

}  // namespace recomp
