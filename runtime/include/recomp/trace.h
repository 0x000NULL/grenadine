// Profile recorder. Stage 6 (profile) reads the JSON this writes to find code the static
// pipeline missed (interpreter entries, indirect-branch misses) and feeds it back.
#pragma once
#include <vector>

#include "common/types.h"

namespace recomp::rt {

struct Trace {
    /// Total EE cycles executed (set from Ctx::cycles when `run` returns).
    u64 cycles_total = 0;
    /// Cycles spent in translated functions (each adds its own block estimate).
    u64 cycles_translated = 0;
    /// PCs at which the dispatch loop entered the interpreter. Sorted ascending, no duplicates.
    std::vector<u32> interp_entries;
    /// PCs that missed the entry table while translation was on. Sorted ascending, no
    /// duplicates.
    std::vector<u32> indirect_misses;
};

/// Record an interpreter entry / indirect miss at `pc`. Each pc is stored once.
void trace_record_interp_entry(Trace* trace, u32 pc);
void trace_record_indirect_miss(Trace* trace, u32 pc);

/// Writes the trace as JSON, deterministic byte for byte:
///   {"cycles_total":N,"cycles_translated":N,"interp_entries":[..],"indirect_misses":[..],
///    "vu_uploads":[],"dyn_code":[]}
/// PCs are decimal integers, ascending. Returns false if the file could not be written.
bool trace_write_json(const Trace& trace, const char* path);

}  // namespace recomp::rt
