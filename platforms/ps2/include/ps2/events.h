// Virtual-clock events and interrupt delivery at safe points (M2.2, DECISIONS #20).
//
// Ctx::next_event is the one pending word: the EE cycle at which something scheduled happens
// (a VBLANK start/end, a timer flag edge, a kernel alarm, a DMA completion (M2.3, ps2/dmac.h),
// the --frames stop), or 0 when
// something must be re-examined now (EI, MTC0 Status, an I_MASK or timer register write, the
// return from an interrupt handler). Whoever runs guest code checks `ctx->cycles >=
// ctx->next_event` only at safe points and then calls events_service():
//   * the interpreter between units (never inside a branch + delay slot),
//   * translated code at every back-edge (RECOMP_POLL, recomp/gen_support.h), and
//   * the dispatch loop (rt::run) whenever translated code returns to it: calls, returns,
//     indirect jumps, hand-overs and function ends.
// Translated code also never runs past an event natively: every block starts with
// RECOMP_BLOCK_GUARD (a block that an event falls due inside runs in the interpreter), and after
// every store, EI and MTC0 the same test against the rest of the block leaves for the dispatcher
// at the next instruction (the write may have scheduled an event, e.g. a DMA completion). So an
// interrupt is taken at the same instruction in both modes (DECISIONS #61, #68; until M4.5 it
// landed per unit vs. per block / back-edge, #20).
//
// events_service brings the devices up to ctx->cycles (ps2/timer.h, ps2/dmac.h), stops the guest at the
// --frames limit, lets the kernel HLE deliver a pending interrupt (INTC, DMAC or a kernel alarm;
// kernel.h) and recomputes ctx->next_event. When no thread can run, the kernel advances the
// clock to events_next_wake() instead of reporting a deadlock.
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2 {

/// Safe-point service (see above). Leaves ctx->next_event > ctx->cycles unless the guest stopped.
void events_service(recomp::rt::Ctx* ctx);

/// Earliest cycle > the last device sync at which something could wake an idle guest: the
/// --frames stop, the next kernel alarm, the next DMA completion, a VBLANK/timer edge on an
/// INTC line that is unmasked and has a handler, or an audsrv period that answers a blocked
/// call or sends a callback (ps2/sif.h iop_next_wake). clock::kNever when nothing is scheduled (a real
/// deadlock).
u64 events_next_wake(const recomp::rt::Ctx* ctx);

/// Idle: advances ctx->cycles to `cycle` (cycles that no instruction executes, kept out of the
/// coverage denominator through Trace::cycles_idle), syncs the devices and applies the --frames
/// stop. `cycle` must be events_next_wake()'s answer.
void events_idle_advance(recomp::rt::Ctx* ctx, u64 cycle);

/// `--frames N`: the guest stops with exit code 0 at the N-th VBLANK start (0 = no limit).
void events_set_frame_limit(u64 frames);
u64 events_frame_limit();

/// Frame observer (M2.5, `--deterministic`): called at the first safe point (or idle advance) at
/// or after each VBLANK start, before the --frames stop is applied and before any interrupt is
/// delivered, with the numbers of the VBLANK starts that happened since the last call
/// (`first`..`last`, 1-based; more than one when the idle clock jumped over several fields).
/// Must not change guest state. nullptr (the default) turns it off.
using FrameHook = void (*)(recomp::rt::Ctx* ctx, u64 first, u64 last, void* user);
void events_set_frame_hook(FrameHook hook, void* user);
/// A second observer with the same contract, called right after the frame hook for the same
/// VBLANK starts: the frame dump (`--dump-dir`, M3.4) reads the display circuits there, so the
/// state hash and the dumped picture describe the same instant.
void events_set_display_hook(FrameHook hook, void* user);

/// Forgets the frame limit and the frame hook's position (the devices are reset by
/// kernel_reset()).
void events_reset();

}  // namespace ps2
