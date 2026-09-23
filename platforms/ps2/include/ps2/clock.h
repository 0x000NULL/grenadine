// The virtual clock (M2.2, DECISIONS #20). Everything time-based in the PS2 model is a pure
// function of Ctx::cycles, the EE cycle counter (294.912 MHz). Nothing reads the host clock.
//
//   BUSCLK      = EE cycles / 2 (147.456 MHz), the TIMER clock (ps2tek "Timers").
//   NTSC field  = 59.94 Hz exactly = 60000/1001 Hz, so one field lasts
//                 294912000 * 1001 / 60000 = 24600576 / 5 EE cycles (4920115.2). The period is a
//                 fixed rational; the k-th VBLANK start is at ceil(k * 24600576 / 5) (k >= 1, so
//                 the first VBLANK starts one field after reset and `--frames N` stops at
//                 cycle ceil(N * 24600576 / 5)).
//   H line      = 1/262.5 field (NTSC: 525 lines per two interlaced fields), i.e.
//                 24600576 / (5 * 262.5) = 49201152 / 2625 EE cycles (18743.3; 9371.6 BUSCLK,
//                 within 0.02% of ps2tek's "9370 BUSCLK cycles per scanline"). Line t starts at
//                 ceil(t * 49201152 / 2625). HBLANK-clocked timers and the kernel alarms
//                 (SetAlarm & co., "H-SYNC ticks") count these lines.
//   VBLANK end  = 22 lines after VBLANK start (ps2tek NTSC "VBON: 22"): field k's VBLANK ends
//                 at ceil((k * 262.5 + 22) lines) = ceil((525k + 44) * 24600576 / 2625).
//
// Integer arithmetic only; 128-bit intermediates keep the products exact for any u64 cycle.
#pragma once
#include "common/types.h"

namespace ps2::clock {

inline constexpr u64 kEeHz = 294912000u;
inline constexpr u64 kFieldNum = 24600576u;  // EE cycles per field = kFieldNum / kFieldDen
inline constexpr u64 kFieldDen = 5u;
inline constexpr u64 kLineNum = 49201152u;   // EE cycles per line = kLineNum / kLineDen
inline constexpr u64 kLineDen = 2625u;
/// Half-lines: a field is 525 of them; VBLANK end is 44 half-lines after VBLANK start.
inline constexpr u64 kHalfLineNum = 24600576u;  // EE cycles per half line = kHalfLineNum / kLineDen
inline constexpr u64 kHalfLinesPerField = 525u;
inline constexpr u64 kVblankHalfLines = 44u;

inline constexpr u64 kNever = ~0ull;

__extension__ typedef unsigned __int128 u128x;

/// floor(a * num / den) and ceil(a * num / den) without overflow; saturates at kNever.
constexpr u64 mul_div_floor(u64 a, u64 num, u64 den) {
    const u128x v = static_cast<u128x>(a) * num / den;
    return v > kNever ? kNever : static_cast<u64>(v);
}
constexpr u64 mul_div_ceil(u64 a, u64 num, u64 den) {
    const u128x v = (static_cast<u128x>(a) * num + (den - 1)) / den;
    return v > kNever ? kNever : static_cast<u64>(v);
}

/// BUSCLK cycles elapsed at EE cycle `c`.
constexpr u64 bus(u64 c) { return c >> 1; }

/// Number of VBLANK starts at or before cycle `c` (= the number of the field being displayed).
constexpr u64 vblank_starts(u64 c) { return mul_div_floor(c, kFieldDen, kFieldNum); }
/// Cycle of the k-th VBLANK start (k >= 1).
constexpr u64 vblank_start_cycle(u64 k) { return mul_div_ceil(k, kFieldNum, kFieldDen); }

/// Number of VBLANK ends at or before cycle `c`.
constexpr u64 vblank_ends(u64 c) {
    const u64 h = mul_div_floor(c, kLineDen, kHalfLineNum);  // half lines elapsed
    return h < kVblankHalfLines + kHalfLinesPerField ? 0 : (h - kVblankHalfLines) / kHalfLinesPerField;
}
/// Cycle of the k-th VBLANK end (k >= 1).
constexpr u64 vblank_end_cycle(u64 k) {
    return mul_div_ceil(k * kHalfLinesPerField + kVblankHalfLines, kHalfLineNum, kLineDen);
}

/// H lines (HBLANK / H-sync ticks) started at or before cycle `c`.
constexpr u64 hlines(u64 c) { return mul_div_floor(c, kLineDen, kLineNum); }
/// Cycle at which line t starts.
constexpr u64 hline_cycle(u64 t) { return mul_div_ceil(t, kLineNum, kLineDen); }

static_assert(vblank_start_cycle(1) == 4920116u, "first VBLANK start: ceil(4920115.2)");
static_assert(vblank_starts(4920115u) == 0 && vblank_starts(4920116u) == 1, "field boundary");
static_assert(vblank_start_cycle(5) == 24600576u, "five fields are an integer number of cycles");
static_assert(hlines(hline_cycle(1000)) == 1000 && hlines(hline_cycle(1000) - 1) == 999, "line boundary");
static_assert(vblank_ends(vblank_end_cycle(3)) == 3 && vblank_ends(vblank_end_cycle(3) - 1) == 2,
              "VBLANK end boundary");

}  // namespace ps2::clock
