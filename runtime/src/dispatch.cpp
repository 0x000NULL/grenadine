#include "recomp/dispatch.h"

#include <cstdio>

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
        if (translate && ctx->handover != 0) {
            // Translated code gave the instruction at pc to the interpreter. Looking pc up again
            // would re-enter that code when pc is also one of its block starts, which hands over
            // again, forever (M1.13, DECISIONS #15). Interpret at least one unit first.
            ctx->handover = 0;
            if (ctx->trace) trace_record_interp_entry(ctx->trace, ctx->pc);
            ps2::interp_step(ctx);
            ps2::interp_run_until_known(ctx, table, translate);
            continue;
        }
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

void gen_bad_entry(Ctx* ctx, u32 fn_entry) {
    std::fprintf(stderr,
                 "recomp: translated function fn_%08x entered at pc=0x%08x, which is not one of its "
                 "block starts (dispatch table bug); stopping with exit %d\n",
                 fn_entry, ctx->pc, kExitBadEntry);
    ctx->exit_code = kExitBadEntry;
    ctx->exited = true;
}

}  // namespace recomp::rt
