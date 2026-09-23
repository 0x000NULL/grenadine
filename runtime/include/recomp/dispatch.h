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

/// Runs until ctx->exited. With `translate` on, every iteration first honours a pending
/// hand-over (ctx->handover, set by RECOMP_REQUEST_INTERP in translated code): the flag is cleared,
/// the pc is recorded as an interpreter entry (not an indirect miss: nothing jumped there
/// indirectly) and the interpreter executes at least one unit (interp_step) before it runs on
/// until the next table entry, even when the hand-over pc is itself a table entry. Otherwise
/// the table is tried; a miss is recorded (indirect miss + interpreter entry) and the
/// interpreter runs until it reaches a table entry. With `translate` off, the interpreter runs
/// until exit. Every iteration that is not a hand-over is a safe point: when ctx->cycles >=
/// ctx->next_event it calls ps2::events_service (devices, --frames stop, interrupt delivery;
/// ps2/events.h) before looking pc up; the interpreter does the same between units. Flushes SIO
/// output on exit and sets ctx->trace->cycles_total = ctx->cycles - trace->cycles_idle.
/// Returns ctx->exit_code.
int run(Ctx* ctx, const EntryTable& table, bool translate);

/// Exit code of a translated function entered at a pc that is none of its block starts (the
/// `default:` of its entry switch). Only a dispatcher/table bug can get there; it is reported
/// and stops the guest instead of returning with pc unchanged, which would spin forever.
inline constexpr int kExitBadEntry = 246;

/// Called by generated code (RECOMP_BAD_ENTRY): logs "recomp: translated function fn_<entry> entered at
/// pc=..." to stderr and stops the guest with kExitBadEntry. `fn_entry` names the function.
void gen_bad_entry(Ctx* ctx, u32 fn_entry);

}  // namespace recomp::rt

// Provided by generated code (stage 4 emit); never defined in the runtime library.
extern "C" {
extern const recomp::rt::EntryTable g_recomp_entries;
}
