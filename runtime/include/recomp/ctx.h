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
    /// COP0 Status/Cause/EPC (plain storage; the kernel HLE and EI/DI/ERET use them directly).
    u32 cop0_status;
    u32 cop0_cause;
    u32 cop0_epc;
    /// COP0 Count is not stored: it increments every EE cycle (ps2tek), so its value is
    /// `cop0_count_bias + u32(cycles)` (ps2::ops::cop0_count). MTC0 Count rewrites the bias.
    u32 cop0_count_bias;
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
    /// Reserved (always 0). The pending word that safe points poll is `next_event` below (M2.2);
    /// this field is kept so the layout up to `handover` stays as it was.
    u32 pending_irq;
    /// Set by the debug exit port (or the kernel HLE's Exit): the dispatch loop stops when
    /// `exited` becomes true and `run` returns `exit_code`.
    int exit_code;
    bool exited;
    /// Optional profile recorder; nullptr when tracing is off.
    Trace* trace;
    /// COP2 = VU0 in macro mode (M1.7; ABI 3). Semantics: ps2::ops VU0 section (r5900_ops.h).
    /// vf[0] is never written and never read: VF0 is the constant (0, 0, 0, 1.0), so readers use
    /// ps2::ops::kVf0 for register 0 (ctx_reset zeroes the storage, which is therefore unused).
    u128 vf[32];
    /// VU0 accumulator (ACC); x = w[0] .. w = w[3] like every VF register.
    u128 vacc;
    /// The COP2 control register file as CFC2/CTC2 number it: vi[0..15] are the 16-bit integer
    /// registers (vi[0] stays 0), vi[16] status, [17] MAC, [18] clipping, [20] R (23-bit
    /// mantissa only), [21] I, [22] Q, [27] CMSAR0, [29] VPU-STAT, [31] CMSAR1. Values that are
    /// constant on hardware (19, 24, ...) are produced by ops::cfc2, not stored.
    u32 vi[32];
    /// VU0 data memory (4 KB). VILWR/VISWR/VLQI/VSQI/VLQD/VSQD address it in 16-byte units.
    u8 vu0_mem[4096];
    /// Hand-over request (M1.13; ABI 4). Translated code sets it to 1 together with ctx->pc
    /// (RECOMP_REQUEST_INTERP, recomp/gen_support.h) when it gives the instruction at pc to the
    /// interpreter. The dispatch loop clears it and interprets at least that one instruction
    /// before it looks up translated code again, so a hand-over pc that is also a table entry
    /// (a block start of the same function) cannot bounce back into the code that handed it
    /// over. 0 at every other time; only the dispatch loop reads it.
    u32 handover;
    /// The pending word of the virtual clock (M2.2; ABI 6; ps2/events.h): the EE cycle at which
    /// the platform must look at its devices again (next VBLANK, timer edge, alarm, --frames
    /// stop), or 0 to force a look at the next safe point (after EI, a Status/I_MASK/timer
    /// write, a handler return). Safe points test `cycles >= next_event`: the interpreter between
    /// units, translated code at back-edges (RECOMP_POLL) and the dispatch loop. Not
    /// architectural state: how often it is recomputed differs between the two modes.
    u64 next_event;
    /// COP0 registers without dedicated fields or special semantics (M1.6; ABI 5), indexed by
    /// register number: Index..Wired (0-6, no TLB model), BadVAddr (8), EntryHi (10), Compare
    /// (11), Config (16), BadPAddr (23), Debug (24), TagLo/TagHi (28/29), ErrorEPC (30). Rules
    /// in ps2::ops (r5900_ops.h, COP0 section); other slots are unused.
    u32 cop0_regs[32];
    /// COP0 register 25, the performance counters: PCCR (control) and the two 32-bit counters.
    /// They count lazily: every access first adds the EE cycles elapsed since cop0_perf_sync
    /// (ps2::ops::cop0_perf_sync), so no per-instruction work is needed. Deterministic: driven
    /// only by Ctx::cycles, never by the host clock.
    u32 cop0_pccr;
    u32 cop0_pcr0;
    u32 cop0_pcr1;
    u64 cop0_perf_sync;
    /// VU0 micro (code) memory, 4 KB, EE-visible at 0x11000000 (ps2tek memory map; mirrored every
    /// 4 KB up to 0x11003FFF). VU0 data memory is vu0_mem above (0x11004000). Plain storage until
    /// VU micro mode exists (M5).
    u8 vu0_micro[4096];
    /// VU1 micro and data memory, 16 KB each, EE-visible at 0x11008000 / 0x1100C000. Plain
    /// storage for M5; nothing executes from them yet.
    u8 vu1_micro[16384];
    u8 vu1_mem[16384];
};

// Offsets generated code may depend on. Changing any of these means bumping kAbiVersion.
static_assert(offsetof(Ctx, gpr) == 0, "Ctx::gpr must be first");
static_assert(offsetof(Ctx, hi) == 512, "Ctx::hi offset is part of the ABI");
static_assert(offsetof(Ctx, lo) == 528, "Ctx::lo offset is part of the ABI");
static_assert(offsetof(Ctx, pc) == 544, "Ctx::pc offset is part of the ABI");
static_assert(alignof(Ctx) == 16, "Ctx must be 16-byte aligned so gpr[] can be loaded with SSE");
static_assert(offsetof(Ctx, vf) % 16 == 0, "Ctx::vf must be 16-byte aligned");

/// Allocates a Ctx plus its RAM and scratchpad (zeroed, 16-byte aligned) and resets it with
/// pc = 0. Returns nullptr only if allocation fails.
Ctx* ctx_create();
/// Frees the Ctx and the buffers it owns. Safe on nullptr.
void ctx_destroy(Ctx* ctx);
/// Zeroes every register, the clock, exit state, RAM and scratchpad, then sets pc = entry_pc.
/// Keeps ram/spr/trace pointers. (Load the image AFTER reset, it wipes memory.)
void ctx_reset(Ctx* ctx, u32 entry_pc);

}  // namespace recomp::rt
