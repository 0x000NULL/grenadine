// Dispatch loop: runs translated functions from the entry table and falls back to the PS2
// interpreter for everything else. Part of the runtime ABI (recomp/abi.h).
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace recomp::rt {

/// A translated function. It executes from ctx->pc (which equals its Entry::addr) until it
/// returns, leaving ctx->pc at the next guest address to run. It adds its cycle estimate to
/// ctx->cycles and, when ctx->trace is set, to ctx->trace->cycles_translated.
using EntryFn = void (*)(Ctx*);

struct Entry {
    u32 addr;
    EntryFn fn;
};

/// Entries sorted ascending by addr, no duplicates. Generated code defines `g_recomp_entries`
/// (below); tests and tools build their own.
struct EntryTable {
    const Entry* entries;
    u32 count;
};

/// Binary search. nullptr when `pc` has no translated entry.
EntryFn lookup(const EntryTable& table, u32 pc);

/// Runs until ctx->exited. With `translate` on, every iteration first tries the table; a miss
/// is recorded (indirect miss + interpreter entry) and the interpreter runs until it reaches a
/// table entry. With `translate` off, the interpreter runs until exit. Flushes SIO output on
/// exit and copies ctx->cycles into ctx->trace->cycles_total. Returns ctx->exit_code.
int run(Ctx* ctx, const EntryTable& table, bool translate);

}  // namespace recomp::rt

// Provided by generated code (stage 4 emit); never defined in the runtime library.
extern "C" {
extern const recomp::rt::EntryTable g_recomp_entries;
}
