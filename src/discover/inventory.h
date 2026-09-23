// Stage 2 artifact: the code inventory. Functions, their basic blocks, the targets of indirect
// jumps and (later) VU microprograms, as one versioned JSON document (inventory.json) so that two
// runs of the pipeline can be diffed and the profile loop (stage 6 -> stage 2) is monotone.
//
// Ordering invariants every producer keeps and inventory_to_json enforces: functions sorted by
// entry and unique, blocks sorted and unique within [entry, end), indirect_targets sorted and
// unique, vu_programs sorted by addr. Addresses are rendered as "0x%08x" strings.
//
// No exceptions, no JSON library: the writer is hand-rolled and the reader is a small tolerant
// parser for this format (unknown keys are ignored, malformed input returns false).
#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace recomp {

/// Where a function was first established. Also the priority order: a symbol beats static
/// analysis, which beats a recorded trace (lower enum value = higher priority).
enum class FnSource : u8 { Symtab, Static, Trace };

/// Stable lower-case spelling used in the JSON ("symtab", "static", "trace").
const char* fn_source_name(FnSource s);

struct Function {
    u32 entry = 0;
    /// Exclusive: the address after the last instruction (+ delay slot) of the last block, or
    /// the next function's entry, whichever is smaller.
    u32 end = 0;
    std::string name;
    /// Sorted, unique basic-block start addresses within [entry, end). Always contains `entry`.
    std::vector<u32> blocks;
    FnSource source = FnSource::Static;
};

struct VuProgram {
    u32 addr = 0;
    u32 size = 0;
    std::string sha256;
};

struct Inventory {
    int version = 1;
    std::string image_sha256;
    std::vector<Function> functions;      // sorted by entry, unique
    std::vector<u32> indirect_targets;    // sorted, unique
    std::vector<VuProgram> vu_programs;   // sorted by addr, unique
};

/// Deterministic JSON rendering. Sorts copies of the arrays, so the text depends only on the
/// set content, never on insertion order. Ends with a newline.
std::string inventory_to_json(const Inventory& inv);

/// Parses text written by inventory_to_json (or a superset of it: unknown keys are skipped,
/// addresses may be "0x..." strings or plain integers). Returns false and leaves `out`
/// unspecified on malformed input. The result is normalized (sorted, unique).
bool inventory_from_json(std::string_view text, Inventory& out);

bool inventory_save(const Inventory& inv, const std::filesystem::path& path);
bool inventory_load(const std::filesystem::path& path, Inventory& out);

/// Union of `prior` and `fresh`. Monotone: nothing present in `prior` disappears. A function in
/// both keeps the higher-priority source (Symtab > Static > Trace) and that side's name, the
/// union of the blocks and the larger `end`. Idempotent: merge(a, a) == a and
/// merge(merge(p, f), f) == merge(p, f). Overlaps created by keeping prior ranges are not
/// truncated here; discover() re-derives ranges from the merged roots on the next round.
Inventory inventory_merge(const Inventory& prior, const Inventory& fresh);

/// Human-readable difference (lines prefixed "+ ", "- ", "~ ") listing functions and blocks
/// added or removed going from `a` to `b`, plus changed function attributes, indirect targets
/// and VU programs. Empty string when the two are equal.
std::string inventory_diff(const Inventory& a, const Inventory& b);

}  // namespace recomp
