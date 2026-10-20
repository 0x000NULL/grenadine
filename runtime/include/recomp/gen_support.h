// Everything a generated translation unit (stage 4 emit, src/emit) includes. Part of the runtime
// ABI (recomp/abi.h): the emitter renders calls to exactly these names.
//
// A generated function is `extern "C" void fn_<entry>(Ctx* ctx)`. It is entered with ctx->pc at
// one of its block starts, runs natively until control leaves the function (or reaches something
// it does not translate), sets ctx->pc to the next guest address and returns to the dispatch
// loop. Per block it adds the block's cycle estimate to ctx->cycles and, when tracing, to
// ctx->trace->cycles_translated (RECOMP_BLOCK_CYCLES). A block that an event falls due inside
// runs in the interpreter instead (RECOMP_BLOCK_GUARD), so events are serviced at the same
// instruction in both modes (DECISIONS #61).
#pragma once
#include "common/types.h"
#include "ps2/r5900_ops.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"
#include "recomp/mem.h"
#include "recomp/trace.h"

namespace recomp::rt {

/// Accounts `n` executed cycles of translated code.
inline void gen_block_cycles(Ctx* ctx, u64 n) {
    ctx->cycles += n;
    if (ctx->trace) ctx->trace->cycles_translated += n;
}

}  // namespace recomp::rt

/// Cycle accounting at a block boundary (or wherever a block hands over early).
#define RECOMP_BLOCK_CYCLES(ctx, n) ::recomp::rt::gen_block_cycles((ctx), (n))

/// Leave translated code: the dispatcher continues at guest address `next` (looked up in the
/// entry table first; the interpreter runs it only if it has no translated entry).
#define RECOMP_RETURN_TO(ctx, next) \
    do {                            \
        (ctx)->pc = (next);         \
        return;                     \
    } while (0)

/// Back-edge poll (M2.2, ps2/events.h): before a `goto` to a block at or before the current one,
/// return to the dispatcher at `next` (the loop head, a block start) once the virtual clock has
/// reached ctx->next_event, so a hot loop cannot keep an interrupt, a VBLANK or the --frames stop
/// waiting. The dispatcher services the event and re-enters at `next`. Placed after the block's
/// RECOMP_BLOCK_CYCLES, so the clock it tests includes the loop body.
#define RECOMP_POLL(ctx, next)                           \
    do {                                                 \
        if ((ctx)->cycles >= (ctx)->next_event) {        \
            (ctx)->pc = (next);                          \
            return;                                      \
        }                                                \
    } while (0)

/// Block guard (M4.5, DECISIONS #61), first statement of every block: the block runs natively
/// only if no event falls due inside it, i.e. ctx->cycles + n <= ctx->next_event with `n` the
/// block's cycles on its longest path. Otherwise it returns to the dispatcher at the block start
/// `here`: with an event already due, the dispatcher services it first (and re-enters here);
/// else the block goes to the interpreter (RECOMP_REQUEST_INTERP), which checks the clock
/// between units and services the event at the same instruction as a --no-translate run.
#define RECOMP_BLOCK_GUARD(ctx, n, here)                                \
    do {                                                                \
        if ((ctx)->cycles + (n) > (ctx)->next_event) {                  \
            if ((ctx)->cycles < (ctx)->next_event) (ctx)->handover = 1u; \
            (ctx)->pc = (here);                                         \
            return;                                                     \
        }                                                               \
    } while (0)

/// A hand-over is `RECOMP_REQUEST_INTERP(ctx);` immediately followed by
/// `RECOMP_RETURN_TO(ctx, pc);`: the instruction at pc goes to the interpreter, and the
/// dispatcher interprets at least that instruction (unit) before it looks up translated code
/// again, even when pc is itself a table entry (Ctx::handover; M1.13, DECISIONS #15).
#define RECOMP_REQUEST_INTERP(ctx) ((ctx)->handover = 1u)

/// The `default:` of a function's entry switch: entered at a pc that is none of its block
/// starts. Reports and stops the guest (exit rt::kExitBadEntry) instead of spinning.
#define RECOMP_BAD_ENTRY(ctx, fn_entry)                  \
    do {                                                 \
        ::recomp::rt::gen_bad_entry((ctx), (fn_entry));  \
        return;                                          \
    } while (0)
