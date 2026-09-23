// Fallback R5900 interpreter entry point, called by the runtime dispatch loop (recomp/dispatch.h)
// for any pc that has no translated function. Implemented in platforms/ps2/src/interp.cpp.
#pragma once
#include "recomp/ctx.h"
#include "recomp/dispatch.h"

namespace ps2 {

/// Interprets from ctx->pc. With `translate` false it runs until ctx->exited. With `translate`
/// true it returns as soon as ctx->pc equals an address in `table` (or ctx->exited), so the
/// dispatch loop can hand over to translated code. Advances ctx->cycles per instruction.
void interp_run_until_known(recomp::rt::Ctx* ctx, const recomp::rt::EntryTable& table,
                            bool translate);

}  // namespace ps2
