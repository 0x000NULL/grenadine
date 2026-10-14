// The virtual clock (M2.2, DECISIONS #20; video modes M3.5c, #20 amended). Everything time-based
// in the PS2 model is a pure function of Ctx::cycles, the EE cycle counter (294.912 MHz) and of
// the history of SetGsCrt calls (the video mode). Nothing reads the host clock.
//
//   BUSCLK      = EE cycles / 2 (147.456 MHz), the TIMER clock (ps2tek "Timers").
//   field       = one VBLANK period. NTSC (the mode at reset): 59.94 Hz exactly = 60000/1001 Hz,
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
// Video modes (M3.5c). SetGsCrt(interlace, mode, ffmd) selects the timing by its `mode` code
// (ps2sdk / gsKit GS_MODE_*): NTSC 0x02, PAL 0x03, DVD 0x72-0x74 (the same as 0x02/0x03/0x50), VGA
// 0x1A-0x4B (VESA timings), DTV 480p 0x50, 1080i 0x51, 720p 0x52, 576p 0x53. A mode is a field
// rate (a rational, Hz) and a line count: `half_lines` per field (525 NTSC = 262.5 lines, PAL 625,
// progressive modes the frame's lines x 2) and the VBLANK length in half lines. The `interlace`
// argument does not change the timing (NTSC 240p would be 262 lines; not modelled, so the
// default NTSC timeline is the same whatever the guest passes). An unknown code keeps NTSC. The
// clock is piecewise: a switch to a different timing starts a new segment at the cycle of the
// call. The VBLANK, H-line and GS HSINT counts continue across the switch (the new field phase
// starts at the switch; the partial field before it is dropped), so every count is monotonic and
// every `*_cycle(k)` / count(c) pair stays exact. A switch to the timing already running is a
// no-op, so a program that only ever calls SetGsCrt(.., NTSC, ..) sees the unchanged M2 clock.
// Past cycles can be queried (the segments are kept).
//
// GS HSINT lines (ps2tek "CSR": HSINT is raised at every HSYNC): counted from the VBLANK start of
// each field, line j = 1, 2, ... at start(field) + ceil(j * line); a field has
// lines_per_field() = (half_lines - 1) / 2 of them (262 NTSC, 312 PAL, 524 480p, 562 1080i), so
// the last one is always before the next VBLANK start and gsKit's `hsync_count` (reset by VSINT)
// is the CRTC scanline within the field. Timers and alarms keep counting the free-running
// H lines above.
//
// Integer arithmetic only; 128-bit intermediates keep the products exact for any u64 cycle.
#pragma once
#include "common/types.h"

namespace ps2::clock {

inline constexpr u64 kEeHz = 294912000u;
inline constexpr u64 kFieldNum = 24600576u;  // NTSC: EE cycles per field = kFieldNum / kFieldDen
inline constexpr u64 kFieldDen = 5u;
inline constexpr u64 kLineNum = 49201152u;   // NTSC: EE cycles per line = kLineNum / kLineDen
inline constexpr u64 kLineDen = 2625u;
/// NTSC half-lines: a field is 525 of them; VBLANK end is 44 half-lines after VBLANK start.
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

/// One entry of the video mode table.
struct VideoMode {
    u32 code;            // SetGsCrt `mode` (GS_MODE_*)
    const char* name;
    u64 hz_num, hz_den;  // field rate in Hz
    u32 half_lines;      // half lines per field
    u32 vblank_half_lines;
    u32 crt_w, crt_h;    // the picture the oracle (Play!) presents; see gs/display.h
};

/// The table entry for a SetGsCrt mode code (NTSC for an unknown one; *known = false then).
const VideoMode& video_mode_for(u32 code, bool* known = nullptr);
/// The mode code currently selected (0x02 NTSC after reset) and its table entry.
u32 video_mode_code();
const VideoMode& video_mode();
/// SetGsCrt at EE cycle `now`: selects the timing of `code`. No-op when the timing is the one
/// already running (the mode code is still recorded for video_mode()).
void set_video_mode(u64 now, u32 code);
/// Back to NTSC at cycle 0 (hw::reset()).
void reset();

/// H lines per field that raise HSINT (see above) for the running mode.
u64 lines_per_field();

/// Number of VBLANK starts at or before cycle `c` (= the number of the field being displayed).
u64 vblank_starts(u64 c);
/// Cycle of the k-th VBLANK start (k >= 1).
u64 vblank_start_cycle(u64 k);

/// Number of VBLANK ends at or before cycle `c`.
u64 vblank_ends(u64 c);
/// Cycle of the k-th VBLANK end (k >= 1).
u64 vblank_end_cycle(u64 k);

/// H lines (HBLANK / H-sync ticks) started at or before cycle `c`.
u64 hlines(u64 c);
/// Cycle at which line t starts.
u64 hline_cycle(u64 t);

/// GS HSINT events (one per scanline of a field, counted from its VBLANK start) at or before `c`.
u64 gs_hsints(u64 c);
/// Cycle of the n-th HSINT (n >= 1).
u64 gs_hsint_cycle(u64 n);

}  // namespace ps2::clock
