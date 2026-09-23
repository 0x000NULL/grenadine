// Fallback R5900 interpreter entry point, called by the runtime dispatch loop (recomp/dispatch.h)
// for any pc that has no translated function. Implemented in platforms/ps2/src/interp.cpp.
//
// Scope at M0: the full integer ISA (SPECIAL/REGIMM/primary loads and stores incl. LQ/SQ and
// the unaligned LWL/LWR/LDL/LDR/SWL/SWR/SDL/SDR family), the pipeline-1 MULT1/DIV1/MADD1 and
// MFHI1/MFLO1 lanes, SA transfers, COP0 + EI/DI/ERET, conditional traps, and (M1.4) every MMI
// instruction via the ps2::ops lane helpers. COP0 (M1.6) is ps2::ops::cop0_mfc0/cop0_mtc0:
// Count ticks with the cycle clock, performance counters PCCR/PCR0/PCR1 (DECISIONS #16).
// The integer ISA, MMI, COP1 (M1.5; BC1x test FCR31.C) and COP2 macro mode (M1.7; BC2x test
// VU0 busy) execute. TLB ops are ignored (no TLB model, logged once). VCALLMS/VCALLMSR (VU0
// micro programs, M5) and BC0x (no CPCOND0 yet) stop the guest with exit 253 and one stderr
// line naming the mnemonic; a stopping BC0x leaves ctx->pc at the branch itself, never in its
// delay slot. SYSCALL goes to the kernel HLE (ps2/kernel.h); an unhandled syscall stops with
// 250, BREAK with 251. See interp.cpp for the register-write rules and the hardware rule for a
// branch in a delay slot (M1.14).
//
// Exit codes the interpreter itself produces (ctx->exit_code, with ctx->exited = true):
//   250  SYSCALL          251  BREAK           252  conditional trap taken
//   253  unimplemented (VCALLMS / BC0x / a runaway chain of branches in delay slots)
//   254  instruction fetch fault                  255  Op::Invalid encoding
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"
#include "recomp/dispatch.h"

namespace ps2 {

/// Interprets from ctx->pc. With `translate` false it runs until ctx->exited. With `translate`
/// true it returns as soon as ctx->pc equals an address in `table` (or ctx->exited), so the
/// dispatch loop can hand over to translated code. Advances ctx->cycles per instruction and
/// never touches ctx->trace (interpreted cycles show up only in cycles_total).
void interp_run_until_known(recomp::rt::Ctx* ctx, const recomp::rt::EntryTable& table,
                            bool translate);

/// Executes exactly one instruction at ctx->pc and leaves ctx->pc at the next instruction to
/// run. A branch or jump executes together with its delay slot as one unit (a not-taken
/// branch-likely annuls the slot: pc advances by 8 and the slot costs no cycles). When the slot
/// holds another taken branch, the unit continues through that branch's own slot as hardware
/// does (interp.cpp, step()), so a unit never ends with a transfer still pending. Does nothing
/// once ctx->exited is set.
void interp_step(recomp::rt::Ctx* ctx);

/// Calls interp_step up to `max_steps` times or until ctx->exited. Returns the number of steps
/// actually executed. A branch plus its delay slot is one step.
u64 interp_run(recomp::rt::Ctx* ctx, u64 max_steps);

}  // namespace ps2
