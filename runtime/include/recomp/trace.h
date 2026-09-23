// Profile recorder. Stage 6 (profile) reads the JSON this writes to find code the static
// pipeline missed (interpreter entries, indirect-branch misses) and feeds it back.
#pragma once
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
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
    /// Optional diagnostic (M1.9): cycles the interpreter executed while translation was on,
    /// keyed by the pc of the unit (instruction, or branch + delay slot) that spent them. Empty
    /// in --no-translate runs. Written to trace.json as "interp_cycles" only when non-empty; its
    /// sum is cycles_total - cycles_translated. Stage 2 ignores it: it explains what keeps
    /// cycles out of translated code.
    std::map<u32, u64> interp_cycles;
    /// Cycles the virtual clock skipped while every guest thread waited (M2.2: the kernel's idle
    /// loop jumps to the next event). No instruction ran in them, so `run` leaves them out of
    /// cycles_total (DECISIONS #18: only executed instructions count). Not written to JSON.
    u64 cycles_idle = 0;
};

/// Record an interpreter entry / indirect miss at `pc`. Each pc is stored once.
void trace_record_interp_entry(Trace* trace, u32 pc);
void trace_record_indirect_miss(Trace* trace, u32 pc);
/// Adds `n` interpreted cycles to the unit at `pc` (Trace::interp_cycles).
void trace_record_interp_cycles(Trace* trace, u32 pc, u64 n);

/// Writes the trace as JSON, deterministic byte for byte:
///   {"cycles_total":N,"cycles_translated":N,"interp_entries":[..],"indirect_misses":[..],
///    "vu_uploads":[],"dyn_code":[]}
/// PCs are decimal integers, ascending. When interp_cycles is non-empty,
/// `"interp_cycles":[[pc,cycles],..]` (ascending pc) follows "indirect_misses". Returns false if the file could not be written.
bool trace_write_json(const Trace& trace, const char* path);

/// Tolerant reader of trace_write_json's format for stage 2: fills `interp_entries` and
/// `indirect_misses` from their integer arrays (sorted, deduplicated) and ignores every other
/// key. Returns false if the file cannot be read or does not look like a JSON object.
///
/// Defined inline because the host tool (`recomp discover --trace`) links recomp_core but not
/// recomp_runtime, and the build's source lists are fixed; the runtime's own trace.cpp only
/// writes.
inline bool trace_load_json(const std::filesystem::path& path, Trace& out) {
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return false;
    std::string text;
    char buf[4096];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof buf, f);
        text.append(buf, n);
        if (n < sizeof buf) break;
    }
    const bool read_ok = std::ferror(f) == 0;
    std::fclose(f);
    if (!read_ok) return false;

    size_t pos = 0;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\n' || text[pos] == '\r' || text[pos] == '\t')) ++pos;
    if (pos >= text.size() || text[pos] != '{') return false;

    // Reads the integer array that follows the first occurrence of `"key":` (whitespace
    // tolerated). Absent key = empty list; malformed array = failure.
    auto read_list = [&text](const char* key, std::vector<u32>& list) -> bool {
        const std::string quoted = std::string("\"") + key + "\"";
        const size_t k = text.find(quoted);
        if (k == std::string::npos) return true;
        size_t p = k + quoted.size();
        auto skip_ws = [&]() {
            while (p < text.size() && (text[p] == ' ' || text[p] == '\n' || text[p] == '\r' || text[p] == '\t')) ++p;
        };
        skip_ws();
        if (p >= text.size() || text[p] != ':') return false;
        ++p;
        skip_ws();
        if (p >= text.size() || text[p] != '[') return false;
        ++p;
        for (;;) {
            skip_ws();
            if (p < text.size() && text[p] == ']') return true;
            if (p >= text.size() || text[p] < '0' || text[p] > '9') return false;
            u64 v = 0;
            while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
                v = v * 10 + static_cast<u64>(text[p] - '0');
                if (v > 0xFFFFFFFFull) return false;
                ++p;
            }
            list.push_back(static_cast<u32>(v));
            skip_ws();
            if (p < text.size() && text[p] == ',') {
                ++p;
                continue;
            }
            if (p < text.size() && text[p] == ']') return true;
            return false;
        }
    };
    Trace t;
    if (!read_list("interp_entries", t.interp_entries)) return false;
    if (!read_list("indirect_misses", t.indirect_misses)) return false;
    auto sort_unique = [](std::vector<u32>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    sort_unique(t.interp_entries);
    sort_unique(t.indirect_misses);
    out = std::move(t);
    return true;
}

}  // namespace recomp::rt
