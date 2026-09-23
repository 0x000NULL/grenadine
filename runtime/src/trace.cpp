#include "recomp/trace.h"

#include <algorithm>
#include <cstdio>

namespace recomp::rt {

namespace {
// Keeps `v` sorted and unique.
void insert_unique(std::vector<u32>& v, u32 pc) {
    auto it = std::lower_bound(v.begin(), v.end(), pc);
    if (it != v.end() && *it == pc) return;
    v.insert(it, pc);
}

bool write_list(std::FILE* f, const std::vector<u32>& v) {
    if (std::fputc('[', f) == EOF) return false;
    for (size_t i = 0; i < v.size(); ++i) {
        if (std::fprintf(f, i ? ",%u" : "%u", static_cast<unsigned>(v[i])) < 0) return false;
    }
    return std::fputc(']', f) != EOF;
}
}  // namespace

void trace_record_interp_entry(Trace* trace, u32 pc) { insert_unique(trace->interp_entries, pc); }
void trace_record_indirect_miss(Trace* trace, u32 pc) { insert_unique(trace->indirect_misses, pc); }
void trace_record_interp_cycles(Trace* trace, u32 pc, u64 n) { trace->interp_cycles[pc] += n; }

bool trace_write_json(const Trace& trace, const char* path) {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    bool ok = std::fprintf(f, "{\"cycles_total\":%llu,\"cycles_translated\":%llu,\"interp_entries\":",
                           static_cast<unsigned long long>(trace.cycles_total),
                           static_cast<unsigned long long>(trace.cycles_translated)) >= 0;
    ok = ok && write_list(f, trace.interp_entries);
    ok = ok && std::fputs(",\"indirect_misses\":", f) != EOF;
    ok = ok && write_list(f, trace.indirect_misses);
    if (!trace.interp_cycles.empty()) {
        ok = ok && std::fputs(",\"interp_cycles\":[", f) != EOF;
        bool first = true;
        for (const auto& [pc, n] : trace.interp_cycles) {
            ok = ok && std::fprintf(f, first ? "[%u,%llu]" : ",[%u,%llu]", static_cast<unsigned>(pc),
                                    static_cast<unsigned long long>(n)) >= 0;
            first = false;
        }
        ok = ok && std::fputc(']', f) != EOF;
    }
    ok = ok && std::fputs(",\"vu_uploads\":[],\"dyn_code\":[]}\n", f) != EOF;
    ok = std::fclose(f) == 0 && ok;
    return ok;
}

}  // namespace recomp::rt
