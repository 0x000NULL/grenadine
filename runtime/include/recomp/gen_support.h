// Everything a generated translation unit (stage 4 emit, src/emit) includes. Part of the runtime
// ABI (recomp/abi.h): the emitter renders calls to exactly these names.
//
// A generated function is `extern "C" void fn_<entry>(Ctx* ctx)`. It is entered with ctx->pc at
// one of its block starts, runs natively until control leaves the function (or reaches something
// it does not translate), sets ctx->pc to the next guest address and returns to the dispatch
// loop. Per block it adds the block's cycle estimate to ctx->cycles and, when tracing, to
// ctx->trace->cycles_translated (RECOMP_BLOCK_CYCLES).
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

/// Leave translated code: the dispatcher continues at guest address `next`.
#define RECOMP_RETURN_TO(ctx, next) \
    do {                            \
        (ctx)->pc = (next);         \
        return;                     \
    } while (0)
