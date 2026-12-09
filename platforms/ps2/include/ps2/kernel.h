// EE kernel HLE (the design plan "Platform module: PS2", HLE paragraph; DECISIONS.md #12).
//
// The fallback interpreter hands every SYSCALL to kernel_syscall(); translated code reaches it
// too, because the emitter ends a block at SYSCALL and hands the syscall pc to the interpreter.
// Calling convention (ps2sdk ee/kernel/src/kernel.S): the number is in $v1, negative for the
// i-variants (syscall_table.h); arguments in $a0..$t0; the result goes to $v0 (sign-extended to
// 64 bits, as the kernel's `sd` of an int does).
//
// What is modelled (behaviour from ps2sdk ee/kernel + libkernel callers and Play! PS2OS.cpp,
// read as references only; see LICENSES.md):
//   * threads: a table of 256 EE threads with priorities 0..127, FIFO order inside a priority,
//     strict-priority preemption on the synchronous calls and on return from an interrupt
//     handler. A thread switch swaps the guest register set in Ctx. Switches only happen inside
//     a syscall, and a syscall always runs with no translated frame on the host stack (both the
//     interpreter and the emitter return to the dispatcher first), so no host fibers are needed
//     yet; the design plan's fibers come back if switches ever happen elsewhere (M2 timers).
//   * semaphores (Create/Delete/Signal/Wait/Poll/Refer + i-variants), heap end, OSD config
//     params (fixed defaults), GetMemorySize = 32 MB, FlushCache, the kernel-patch calls ps2sdk
//     crt0 makes (SetSyscall / Copy / GetEntryAddress / _InitTLB / _SetTLBEntry), Exit.
//   * INTC / DMAC handler tables and enable masks, kernel alarms (M2.2). Sources: DMAC channel
//     completion (D_STAT CIS & CIM; SIF0 from the HLE IOP, the other channels from
//     ps2/dmac.h at their scheduled completion cycle, M2.3), INTC lines (I_STAT & I_MASK; VBLANK
//     start/end and TIMER0-3 from ps2/timer.h) and due alarms (H-sync ticks, ps2/clock.h). A
//     source is delivered at the end of a syscall, at a safe point (kernel_deliver_interrupt,
//     ps2/events.h) when the running thread has interrupts enabled, or from the idle loop,
//     which advances the virtual clock to the next wake-up event when every thread waits.
//     A handler runs on a kernel stack in low RAM and returns through a two
//     instruction trampoline that issues a private syscall number (kHleHandlerReturn).
//   * SIF: SifSetDma / SifSetDChain / SifGetReg / SifSetReg / SifDmaStat (+ i-variants) are
//     forwarded to the SIF + IOP HLE (ps2/sif.h).
//
// All state is process-wide (one guest per process). kernel_reset() drops it; ctx_reset does
// not know about it, so tests call kernel_reset() between guests. Nothing reads a wall clock.
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2 {

/// Exit codes the kernel HLE produces itself (the interpreter's own are 250..255, interp.h).
///   249  guest deadlock: the running thread blocked, no thread is runnable, no interrupt is
///        pending and nothing that could wake one is scheduled (no alarm, no unmasked
///        VBLANK/timer line with a handler, no --frames stop; e.g. WaitSema on a zero semaphore
///        nothing can signal). Scheduled events make the idle loop advance the clock instead.
///   248  guest livelock the HLE can prove: the same unknown SIF RPC server id was bound
///        kBindRetryLimit times (ps2sdk clients retry a failed bind forever).
///   247  kernel HLE fault: a syscall used in a way the model cannot continue from (e.g. a
///        thread switch requested from inside an interrupt handler, a corrupt thread table).
/// When every thread has ended (dormant or deleted) and nothing is pending, the guest is over
/// and stops with exit code 0 (2015-era ps2sdk crt0 ends that way without calling Exit).
inline constexpr int kExitDeadlock = 249;
inline constexpr int kExitRpcLivelock = 248;
inline constexpr int kExitKernelFault = 247;

/// Private syscall number of the interrupt-handler return trampoline. Not a ps2sdk number
/// (ps2sdk's magnitudes are all < 0x100).
inline constexpr s32 kHleHandlerReturn = 0x7E00;

/// Guest addresses the kernel HLE owns in the EE kernel area of RAM (0x00000000..0x0007FFFF,
/// never loaded by a user ELF; ps2sdk's own kernel patches land at 0x74000..0x77FFF).
inline constexpr u32 kKernelTrampolineAddr = 0x0007F000u;  // 2 instructions
inline constexpr u32 kKernelIrqStackTop = 0x0007E000u;     // interrupt handler stack, grows down

/// Handles the SYSCALL at ctx->pc. Returns false (ctx untouched) when the number is not
/// modelled; the interpreter then stops with its exit 250. Returns true when handled: ctx->pc
/// is the next guest pc to run (the syscall pc + 4, or another thread, or an interrupt
/// handler), and ctx->exited may be set (Exit, deadlock, fault).
bool kernel_syscall(recomp::rt::Ctx* ctx);

/// Forgets every thread, semaphore, handler, alarm, OSD/heap setting, the SIF/IOP state, the
/// TIMER/INTC/GS/DMAC/GIF/VIF1 device state (ps2/timer.h, ps2/gs.h, ps2/dmac.h, ps2/gif.h,
/// ps2/vif.h) and the --frames limit (ps2/events.h).
void kernel_reset();

// --------------------------------------------------------- interrupts (M2.2, ps2/events.h)
/// At a safe point (ps2/events.h): if a thread runs with interrupts enabled (Status IE and EIE
/// set, EXL and ERL clear) and no handler is active, enters the next pending source (DMAC
/// channel, INTC line, due kernel alarm): saves the thread's registers and redirects ctx->pc to
/// the handler. Returns true if it did.
bool kernel_deliver_interrupt(recomp::rt::Ctx* ctx);
/// Cycle at which the earliest kernel alarm is due (clock::kNever if none is set).
u64 kernel_next_alarm_cycle();
/// True when INTC `line` has at least one handler (AddIntcHandler).
bool kernel_intc_has_handler(int line);

// ------------------------------------------------------------------ introspection (tests)
/// Thread id of the running thread (0 before SetupThread).
int kernel_current_thread();
/// ps2sdk THS_* status of thread `id`, 0 if the id is unused.
u32 kernel_thread_status(int id);
/// Current priority of thread `id`, -1 if unused.
int kernel_thread_priority(int id);
/// Count of semaphore `id`, -1 if unused.
int kernel_sema_count(int id);
/// Number of guest interrupt handlers that have run (DMAC + INTC + alarm callbacks).
u64 kernel_handlers_run();
/// Number of kernel alarms currently set.
int kernel_alarm_count();

}  // namespace ps2
