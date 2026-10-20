// EE TIMER0-3, the INTC and the VBLANK/HBLANK signal source (M2.2, DECISIONS #20).
//
// Registers (ps2tek "Timers", "INTC"):
//   0x10000000 + n*0x800   Tn_COUNT  16-bit counter; writes set it.
//            + 0x10        Tn_MODE   0-1 CLKS (0 BUSCLK, 1 BUSCLK/16, 2 BUSCLK/256, 3 HBLANK),
//                                    2 gate enable, 3 gate type, 4-5 gate mode, 6 ZRET (clear
//                                    the counter when it reaches COMP), 7 CUE (count enable),
//                                    8 CMPE, 9 OVFE (interrupt enables), 10 EQUF, 11 OVFF
//                                    (interrupt flags, write 1 to clear).
//            + 0x20        Tn_COMP   16-bit compare value.
//            + 0x30        Tn_HOLD   T0/T1 only (value captured on an SBUS interrupt): storage.
//   0x1000F000             I_STAT    bits 0-14 interrupt flags, write 1 to clear.
//   0x1000F010             I_MASK    bits 0-14, 1 = enabled, write 1 to reverse.
// INTC lines (ps2sdk kernel.h): 0 GS, 1 SBUS, 2 VBLANK start, 3 VBLANK end, 4 VIF0, 5 VIF1,
// 6 VU0, 7 VU1, 8 IPU, 9-12 TIMER0-3, 13 SFIFO, 14 VU0 watchdog.
//
// Model: every counter is a pure function of Ctx::cycles (ps2/clock.h), evaluated lazily. A
// timer remembers its count at the tick index of its last synchronisation; any register access
// (and the event service at safe points, ps2/events.h) first brings every timer and the VBLANK
// source up to the cycle of the access, setting EQUF/OVFF and the INTC line on each 0 -> 1 flag
// edge (ps2tek: "timer interrupts are edge-triggered"). Assumptions no allowed source settles,
// pinned by tests/unit/timer_test.cpp:
//   * A flag is set only when its enable bit (CMPE/OVFE) is set.
//   * ZRET: the counter becomes COMP (compare event), and the next tick makes it 0, so the
//     period is COMP + 1 ticks. A counter above COMP runs up to 0xFFFF and overflows first.
//   * The FFFF -> 0 step is an overflow also when ZRET produced it (COMP = 0xFFFF).
//   * The gate (MODE bit 2) is not modelled: a gated timer counts as if ungated (logged once).
//   * An MMIO access sees the cycle of its instruction in both modes: translated code passes its
//     block's cycles so far to the memory helpers (rt::MmioClock, DECISIONS #61; until M4.5 it
//     saw the cycle of its block start).
// State is process-wide, like the kernel HLE (reset by kernel_reset()).
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::hw {

using recomp::rt::Ctx;

inline constexpr int kIntcGs = 0;
inline constexpr int kIntcVblankStart = 2;
inline constexpr int kIntcVblankEnd = 3;
inline constexpr int kIntcTimer0 = 9;
inline constexpr int kIntcTimer3 = 12;
inline constexpr u32 kIntcLinesMask = 0x7FFFu;

inline constexpr u32 kModeClks = 3u;
inline constexpr u32 kModeGate = 1u << 2;
inline constexpr u32 kModeZret = 1u << 6;
inline constexpr u32 kModeCue = 1u << 7;
inline constexpr u32 kModeCmpe = 1u << 8;
inline constexpr u32 kModeOvfe = 1u << 9;
inline constexpr u32 kModeEquf = 1u << 10;
inline constexpr u32 kModeOvff = 1u << 11;

/// TIMER block 0x10000000..0x10001FFF and INTC 0x1000F000..0x1000F01F. `width` in bytes.
u64 timer_read(Ctx* ctx, u32 phys, u32 width);
void timer_write(Ctx* ctx, u32 phys, u32 width, u64 value);
u64 intc_read(Ctx* ctx, u32 phys, u32 width);
void intc_write(Ctx* ctx, u32 phys, u32 width, u64 value);

/// Brings the timers and the VBLANK lines up to cycle `now` (flags, I_STAT). A `now` earlier
/// than the last synchronisation (a reset Ctx) re-bases the model without raising anything.
void sync(u64 now);
/// Earliest cycle after the last sync() at which sync() would set a timer flag or an INTC line
/// (VBLANK start/end, timer compare/overflow edges); clock::kNever if none.
u64 next_event();
/// Earliest cycle after the last sync() at which INTC `line` is raised by the model (VBLANK
/// start/end, a timer edge); clock::kNever for lines nothing here raises.
u64 next_line_event(int line);

u32 intc_stat();
u32 intc_mask();
/// Raises INTC `line` (sets its I_STAT bit).
void intc_raise(int line);
/// Clears I_STAT bit `line` (the kernel's dispatcher acknowledges before calling handlers).
void intc_ack(int line);
/// Sets or clears I_MASK bit `line` (_EnableIntc / _DisableIntc). Returns the old state.
bool intc_set_mask(int line, bool enabled);

/// Forgets every register value and the synchronisation point.
void reset();

// ---------------------------------------------------------------- pure counter model (tests)
struct CounterStep {
    u16 count;      // counter value after the ticks
    bool compare;   // the counter became COMP at least once
    bool overflow;  // the counter stepped from 0xFFFF to 0 at least once
};
/// Advances a 16-bit counter at `count` by `ticks` ticks with compare value `comp` and ZRET.
CounterStep counter_advance(u16 count, u16 comp, bool zret, u64 ticks);
/// Ticks from `count` until the next compare (`overflow` false) or overflow (true) event;
/// clock::kNever if it never happens.
u64 counter_distance(u16 count, u16 comp, bool zret, bool overflow);

}  // namespace ps2::hw
