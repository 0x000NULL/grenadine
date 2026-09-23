#include "recomp/dispatch.h"

#include <cstdio>

#include "ps2/events.h"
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

namespace {

/// One interpreter unit, its cycles attributed to its pc in Trace::interp_cycles.
void step_traced(Ctx* ctx) {
    const u32 pc = ctx->pc;
    const u64 c0 = ctx->cycles;
    ps2::interp_step(ctx);
    trace_record_interp_cycles(ctx->trace, pc, ctx->cycles - c0);
}

/// ps2::interp_run_until_known, plus the per-pc cycle histogram when a trace is recorded and
/// translation is on (the only case in which interpreted cycles are "missed" coverage).
void run_until_known(Ctx* ctx, const EntryTable& table, bool translate) {
    if (!ctx->trace || !translate) {
        ps2::interp_run_until_known(ctx, table, translate);
        return;
    }
    while (!ctx->exited) {
        if (ctx->cycles >= ctx->next_event) {
            ps2::events_service(ctx);  // safe point between units (ps2/events.h)
            if (ctx->exited) break;
        }
        if (lookup(table, ctx->pc) != nullptr) break;
        step_traced(ctx);
    }
}

}  // namespace

int run(Ctx* ctx, const EntryTable& table, bool translate) {
    while (!ctx->exited) {
        if (translate && ctx->handover != 0) {
            // Translated code gave the instruction at pc to the interpreter. Looking pc up again
            // would re-enter that code when pc is also one of its block starts, which hands over
            // again, forever (M1.13, DECISIONS #15). Interpret at least one unit first.
            ctx->handover = 0;
            if (ctx->trace) {
                trace_record_interp_entry(ctx->trace, ctx->pc);
                step_traced(ctx);
            } else {
                ps2::interp_step(ctx);
            }
            run_until_known(ctx, table, translate);
            continue;
        }
        if (ctx->cycles >= ctx->next_event) {
            // Safe point: translated code returned here (call, return, indirect jump, back-edge
            // poll, function end). May stop the guest (--frames) or redirect pc to a handler.
            ps2::events_service(ctx);
            if (ctx->exited) break;
        }
        if (translate) {
            if (EntryFn fn = lookup(table, ctx->pc)) {
                fn(ctx);
                continue;
            }
            if (ctx->trace) trace_record_indirect_miss(ctx->trace, ctx->pc);
        }
        if (ctx->trace) trace_record_interp_entry(ctx->trace, ctx->pc);
        run_until_known(ctx, table, translate);
    }
    ps2::mmio_flush(ctx);
    if (ctx->trace) ctx->trace->cycles_total = ctx->cycles - ctx->trace->cycles_idle;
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
