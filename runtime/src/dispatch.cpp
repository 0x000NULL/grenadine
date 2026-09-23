#include "recomp/dispatch.h"

#include "ps2/interp.h"
#include "ps2/mmio.h"
#include "recomp/trace.h"

namespace recomp::rt {

EntryFn lookup(const EntryTable& table, u32 pc) {
    u32 lo = 0;
    u32 hi = table.count;
    while (lo < hi) {
        const u32 mid = lo + (hi - lo) / 2;
        const u32 a = table.entries[mid].addr;
        if (a == pc) return table.entries[mid].fn;
        if (a < pc)
            lo = mid + 1;
        else
            hi = mid;
    }
    return nullptr;
}

int run(Ctx* ctx, const EntryTable& table, bool translate) {
    while (!ctx->exited) {
        if (translate) {
            if (EntryFn fn = lookup(table, ctx->pc)) {
                fn(ctx);
                continue;
            }
            if (ctx->trace) trace_record_indirect_miss(ctx->trace, ctx->pc);
        }
        if (ctx->trace) trace_record_interp_entry(ctx->trace, ctx->pc);
        ps2::interp_run_until_known(ctx, table, translate);
    }
    ps2::mmio_flush(ctx);
    if (ctx->trace) ctx->trace->cycles_total = ctx->cycles;
    return ctx->exit_code;
}

}  // namespace recomp::rt
