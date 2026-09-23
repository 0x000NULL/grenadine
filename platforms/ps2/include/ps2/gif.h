// GIF: PATH3 GIFtag parsing into the GS register file (M2.3, DECISIONS #23).
//
// Sources of PATH3 data: DMAC channel 2 (ps2/dmac.h) and EE writes to the GIF FIFO window
// 0x10006000..0x10006FFF (a 128-bit store arrives as two 64-bit halves, low first). PATH1/PATH2
// (VU1 XGKICK, VIF1 DIRECT) are M5.
//
// GIFtag (ps2tek "GIF"): bits 0-14 NLOOP, 15 EOP, 46 PRE, 47-57 PRIM, 58-59 FLG (0 PACKED,
// 1 REGLIST, 2/3 IMAGE), 60-63 NREG (0 = 16), 64-127 REGS (4-bit descriptors, first in the low
// nibble). NLOOP = 0: nothing but EOP is used and the next qword is another tag. The parser keeps
// its position across qwords, DMA transfers and FIFO writes, so a primitive may be split anywhere.
//   PACKED   one qword per descriptor, NREG descriptors per loop; PRE writes the tag's PRIM
//            field to PRIM first (PACKED only). Descriptor formats (qword bits -> GS register):
//              0 PRIM   bits 0-10 -> PRIM
//              1 RGBAQ  R 0-7, G 32-39, B 64-71, A 96-103; Q = the Q of the last PACKED ST
//              2 ST     S 0-31, T 32-63 -> ST; bits 64-95 become that internal Q
//              3 UV     U 0-13, V 32-45 -> UV (U | V << 16)
//              4 XYZF2  X 0-15, Y 32-47, Z 68-91, F 100-107 -> XYZF2 (XYZF3 when bit 111 ADC)
//              5 XYZ2   X 0-15, Y 32-47, Z 64-95 -> XYZ2 (XYZ3 when bit 111 ADC)
//              6-9      TEX0_1/TEX0_2/CLAMP_1/CLAMP_2 <- bits 0-63
//              A FOG    F 100-107 -> FOG bits 56-63
//              B        reserved: dropped, logged once
//              C/D      XYZF3/XYZ3 in the XYZF2/XYZ2 formats
//              E A+D    bits 0-63 -> the GS register at bits 64-71
//              F NOP    dropped
//   REGLIST  64 bits per descriptor, written as-is to GS register 0x0-0xD; descriptors E/F
//            output nothing. When NREG * NLOOP is odd the last 64 bits of the qword are padding.
//   IMAGE    NLOOP qwords, each written as two 64-bit HWREG writes (low half first).
// GS register writes go through gs::gp_write (ps2/gs.h), which returns the CSR event bits they
// raise (SIGNAL, FINISH). The DMAC applies those at the transfer's completion cycle, the FIFO
// window at once.
//
// GIF registers 0x10003000..0x100037FF: GIF_CTRL (bit 0 RST resets the PATH3 parser; the rest
// stored), GIF_MODE (stored), GIF_STAT (reads 0: idle, FIFO empty - transfers complete
// atomically), GIF_TAG0-3 (the last GIFtag read, low word first), GIF_CNT/GIF_P3CNT/GIF_P3TAG
// (read 0). Anything else in the block reads 0 and ignores writes.
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::gif {

using recomp::rt::Ctx;

inline constexpr u32 kFlgPacked = 0, kFlgReglist = 1, kFlgImage = 2;

/// Feeds one PATH3 qword (lo = bits 0-63, hi = 64-127). `is_dma_tag`: the qword is a DMAtag
/// the DMAC transferred because of CHCR.TTE; it is skipped. Returns the CSR event bits raised.
u32 path3_qword(u64 lo, u64 hi, bool is_dma_tag = false);

/// GIF register block 0x10003000..0x100037FF and FIFO 0x10006000..0x10006FFF. `width` in bytes.
u64 mmio_read(Ctx* ctx, u32 phys, u32 width);
void mmio_write(Ctx* ctx, u32 phys, u32 width, u64 value);
u64 fifo_read(Ctx* ctx, u32 phys, u32 width);
void fifo_write(Ctx* ctx, u32 phys, u32 width, u64 value);

/// True between a GIFtag with NLOOP > 0 and the end of its data.
bool in_primitive();
/// Number of GIFtags parsed / tags with EOP seen (tests, M3).
u64 tags_seen();
u64 eops_seen();

/// Resets the PATH3 parser and the registers (GIF_CTRL.RST, ResetEE(INIT_GIF)).
void reset();

}  // namespace ps2::gif
