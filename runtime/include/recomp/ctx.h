// Guest CPU context. One Ctx is the whole EE state a translated function or the interpreter
// touches: registers, the virtual clock, and the owned RAM / scratchpad buffers.
//
// The layout is part of the runtime ABI (recomp/abi.h, kAbiVersion): generated code may address
// gpr/hi/lo/pc by the byte offsets static_asserted below. Ctx is a standard-layout struct with
// no C++-only members, so it can be passed through `extern "C"` entry points unchanged.
#pragma once
#include <cstddef>

#include "common/types.h"

namespace recomp::rt {

struct Trace;

/// EE main RAM (32 MB) and scratchpad (16 KB). Both buffers are 16-byte aligned and owned by
/// the Ctx (see ctx_create / ctx_destroy).
inline constexpr u32 kRamSize = 32u << 20;
inline constexpr u32 kSprSize = 16u << 10;

struct alignas(16) Ctx {
    /// General purpose registers, full 128-bit R5900 width. gpr[0] is $zero and stays 0
    /// forever: every writer must skip it (mem helpers never touch gpr).
    u128 gpr[32];
    /// HI/LO. The pipeline-1 halves (HI1/LO1, used by MULT1/DIV1/MFHI1/MFLO1) live in d[1],
    /// the classic HI/LO in d[0] — the R5900's own layout.
    u128 hi;
    u128 lo;
    /// Program counter (guest virtual address of the next instruction to execute).
    u32 pc;
    /// SA register (shift amount for QFSRV).
    u32 sa;
    /// COP0: only what the interrupt-enable model needs at M0.
    u32 cop0_status;
    u32 cop0_cause;
    u32 cop0_epc;
    u32 cop0_count;
    /// COP1 (FPU): raw bit patterns, present so the layout is settled; unused at M0.
    u32 fpr[32];
    u32 fcr31;
    u32 acc;
    /// Virtual clock in EE cycles; advanced by every executed instruction (interpreter) or by
    /// the per-block estimate (translated code).
    u64 cycles;
    /// Main RAM (kRamSize bytes) and scratchpad (kSprSize bytes). Owned by the runtime.
    u8* ram;
    u8* spr;
    /// Pending interrupt word, polled at safe points (back-edges / calls). 0 = nothing pending.
    u32 pending_irq;
    /// Set by the debug exit port (or the kernel HLE's Exit): the dispatch loop stops when
    /// `exited` becomes true and `run` returns `exit_code`.
    int exit_code;
    bool exited;
    /// Optional profile recorder; nullptr when tracing is off.
    Trace* trace;
};

// Offsets generated code may depend on. Changing any of these means bumping kAbiVersion.
static_assert(offsetof(Ctx, gpr) == 0, "Ctx::gpr must be first");
static_assert(offsetof(Ctx, hi) == 512, "Ctx::hi offset is part of the ABI");
static_assert(offsetof(Ctx, lo) == 528, "Ctx::lo offset is part of the ABI");
static_assert(offsetof(Ctx, pc) == 544, "Ctx::pc offset is part of the ABI");
static_assert(alignof(Ctx) == 16, "Ctx must be 16-byte aligned so gpr[] can be loaded with SSE");

/// Allocates a Ctx plus its RAM and scratchpad (zeroed, 16-byte aligned) and resets it with
/// pc = 0. Returns nullptr only if allocation fails.
Ctx* ctx_create();
/// Frees the Ctx and the buffers it owns. Safe on nullptr.
void ctx_destroy(Ctx* ctx);
/// Zeroes every register, the clock, exit state, RAM and scratchpad, then sets pc = entry_pc.
/// Keeps ram/spr/trace pointers. (Load the image AFTER reset, it wipes memory.)
void ctx_reset(Ctx* ctx, u32 entry_pc);

}  // namespace recomp::rt
