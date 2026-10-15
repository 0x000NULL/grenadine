// GS display circuits (PCRTC) -> one progressive RGB frame (M3.4).
//
// Registers (privileged, layouts as ps2sdk's gs_privileged.h GS_SET_* macros build them; ps2tek
// lists the addresses):
//   PMODE    0x12000000  EN1 0, EN2 1, CRTMD 2-4, MMOD 5 (1 = blend with ALP), AMOD 6,
//                        SLBG 7 (1 = blend circuit 1 with BGCOLOR instead of circuit 2), ALP 8-15.
//   SMODE2   0x12000020  INT 0, FFMD 1, DPMS 2-3.
//   DISPFB1/2 0x12000070/90  FBP 0-8 (x2048 words = 32 blocks), FBW 9-14 (x64 px), PSM 15-19,
//                        DBX 32-42, DBY 43-53: the buffer's upper-left pixel that is shown.
//   DISPLAY1/2 0x12000080/A0 DX 0-11 (VCK), DY 12-22 (raster lines), MAGH 23-26, MAGV 27-28,
//                        DW 32-43, DH 44-54.
//   BGCOLOR  0x120000E0  R 0-7, G 8-15, B 16-23.
//
// Model (DECISIONS.md, the M3.4 entry):
//   1. Display rectangle of a circuit, in buffer pixels (the rule Play!'s GSHandler applies, so
//      both sides crop the same area): w = (DW + 1) / (MAGH + 1), h = (DH + 1) / (MAGV + 1),
//      x = DX / (MAGH + 1), y = DY / (MAGV + 1); h > max(640, frame lines of the video mode: active
//      half lines, / 2 when progressive; 720p 720, 1080i 1080) is halved (Play! halves above 640
//      in every mode, which cuts gsKit's 720p / 1080i pictures in half); with SMODE2 INT = 1 and
//      FFMD = 1 (interlaced frame mode: one field shows every other line) h and y are halved.
//      The picture is the w x h pixels at (DBX + i, DBY + j) of the DISPFB buffer (coordinates
//      mod 2048). DISPFB PSM 0 CT32, 1 CT24, 2 CT16, 0x0A CT16S; any other value is read as CT32
//      (logged once). 16-bit pixels expand as c << 3 per channel; alpha: CT32 its A byte, CT24
//      0x80, CT16/16S A ? 0x80 : 0.
//   2. Merge at display resolution. One circuit enabled: its picture as is. Both enabled: a
//      canvas spanning both rectangles (origin = the smaller DX/DY), each circuit placed at its
//      offset; circuit 1 is blended over the other input (circuit 2, or BGCOLOR when SLBG = 1;
//      black where circuit 2 does not reach) with a = ALP (MMOD = 1) or min(2 * pixel alpha, 255)
//      of circuit 1 (MMOD = 0): out = (c1 * a + c2 * (255 - a) + 127) / 255. Neither enabled: an
//      empty picture. The merge arithmetic is inferred (no allowed source states it; ps2tek
//      has no PMODE section) and no current target enables both circuits.
//   3. Output: that picture resampled to the CRT size of the video mode SetGsCrt selected
//      (ps2/clock.h video_mode(): Play!'s CGSHandler::GetCrtWidth/Height, 640 x 448 NTSC - also
//      the default and every mode Play! has no entry for -, 640 x 512 PAL, 640 x 480 VGA
//      640@60/75, 720 x 480 480p; kFrameWidth x kFrameHeight is the NTSC one), bilinear at pixel centres with clamp-to-edge in exact integer arithmetic (a
//      same-size picture is copied unchanged). This is the size Play! presents (docs/oracle.md:
//      640x448 for NTSC, graph's 512-wide buffer stretched), so recomp and oracle frames compare
//      pixel for pixel without resampling in the SSIM tool. Empty picture -> black frame.
//   4. Per-scanline latch (hires, DECISIONS #41). A program that draws each horizontal strip of a
//      field just in time as the beam passes (gsKit hires: 3 passes reuse one VRAM area) is shown as
//      the assembled field, not as a VBLANK snapshot. While HSINT is unmasked in IMR, latch_flush(t)
//      - called before every VRAM write, before a display register changes and at each VBLANK -
//      reads out the rows of the displayed rectangle whose scan line (DY, halved when interlaced,
//      + row * (MAGV + 1) lines from the field's VBLANK start, the line count of the GS HSINT, ps2/clock.h)
//      is <= the lines elapsed at t, from VRAM as it is then. When the field ends the rows still
//      missing are read out and the field becomes the published one; display_native() uses its
//      rows and reads any other from VRAM. With HSINT masked nothing is latched, so such programs
//      keep the plain snapshot at the time of the call. A change of the display rectangle in the
//      middle of a field drops the field's latch.
//      shortcut: latches only while HSINT is unmasked, upgrade when a program keeps HSINT masked
//      and changes display mid-frame.
#pragma once
#include <vector>

#include "common/types.h"

namespace ps2::gs {

inline constexpr u32 kFrameWidth = 640;
inline constexpr u32 kFrameHeight = 448;

/// RGB8 image, rows top to bottom, 3 bytes per pixel.
struct Image {
    u32 width = 0;
    u32 height = 0;
    std::vector<u8> rgb;
};

struct DisplayRect {
    u32 x = 0, y = 0, w = 0, h = 0;
};

/// Display rectangle of circuit 0 (DISPLAY1) or 1 (DISPLAY2), rule 1 above.
DisplayRect display_rect(u32 circuit);
/// The merged picture at display resolution (rule 2; 0 x 0 when no circuit is enabled).
Image display_native();
/// The frame: display_native() resampled to kFrameWidth x kFrameHeight (rule 3).
Image display_frame();
/// Rule 4: reads out the rows scanned by EE cycle `cycle` (cheap no-op while HSINT is masked).
void latch_flush(u64 cycle);
void latch_reset();
/// Bilinear resample used by display_frame (exposed for tests).
Image resample(const Image& src, u32 width, u32 height);

}  // namespace ps2::gs
