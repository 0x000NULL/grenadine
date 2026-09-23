// PLACEHOLDER: STATUS.md task 9 replaces this body with the full integer-ISA interpreter. It
// exists only so recomp_ps2 links; it never executes guest code.
#include "ps2/interp.h"

#include <cstdio>

namespace ps2 {

void interp_run_until_known(recomp::rt::Ctx* ctx, const recomp::rt::EntryTable&, bool) {
    std::fprintf(stderr, "interp: not implemented (pc=0x%08x)\n", ctx->pc);
    ctx->exit_code = 254;
    ctx->exited = true;
}

}  // namespace ps2
