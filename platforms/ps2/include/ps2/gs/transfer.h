// GS transfers (M3.4): host->local, local->host and local->local, driven by the general
// registers BITBLTBUF/TRXPOS/TRXREG/TRXDIR/HWREG (ps2tek "GS Transfers").
//
// Registers (bit fields per ps2tek):
//   BITBLTBUF 0x50  SBP 0-13 (blocks), SBW 16-21 (x64 px), SPSM 24-29, DBP 32-45, DBW 48-53,
//                   DPSM 56-61.
//   TRXPOS    0x51  SSAX 0-10, SSAY 16-26, DSAX 32-42, DSAY 48-58, DIR 59-60 (local->local
//                   order: 0 upper-left -> lower-right, 1 lower-left -> upper-right,
//                   2 upper-right -> lower-left, 3 lower-right -> upper-left).
//   TRXREG    0x52  RRW 0-11, RRH 32-43 (pixels).
//   TRXDIR    0x53  XDIR 0-1: 0 host->local, 1 local->host, 2 local->local, 3 off.
//   HWREG     0x54  64 bits of host->local data.
// Semantics modelled here:
//   * Writing TRXDIR starts a transfer with BITBLTBUF/TRXPOS/TRXREG as they are at that moment
//     (later writes to them do not affect a running transfer). A new TRXDIR write abandons a
//     transfer that has not finished (logged once). XDIR 3 just stops. RRW or RRH = 0: nothing.
//   * Pixel (i, j) of the RRW x RRH rectangle is at ((SA X + i) mod 2048, (SA Y + j) mod 2048)
//     of the buffer (ps2tek: "X and Y wrap around if they exceed 2048").
//   * Host->local: the HWREG doublewords form one little-endian bit stream, pixels of
//     psm_transfer_bits(DPSM) bits each (4-bit pixels low nibble first, PSMCT24/Z24 3 bytes per
//     pixel, T8H/T4HL/T4HH 8/4 bits), filled left to right, top to bottom; rows are not padded.
//     GIF IMAGE mode is the same stream (gif.cpp writes each qword as two HWREG doublewords).
//     Each pixel goes through write_pixel, so only its own field of the word changes. The bits of
//     the doubleword that holds the last pixel beyond that pixel, and any HWREG data while no
//     host->local transfer runs, are dropped (logged once).
//   * Local->local: done at the TRXDIR write, pixel by pixel in the TRXPOS DIR order, each read
//     from the source and immediately written to the destination, so overlapping rectangles
//     behave as the chosen order implies. ps2tek requires equal bits per pixel on both sides;
//     when they differ the value is copied as read and truncated by the destination field
//     (logged once).
//   * Local->host: the source rectangle becomes the same bit stream, read 64 bits at a time with
//     read64() (the last doubleword zero-padded). The EE side of the readback (VIF1 FIFO
//     0x10005000 / DMAC channel 1 with DIR = 0) is not wired: mmio.cpp and dmac.cpp do not route
//     it yet, and no current target reads VRAM back (docs/gskit-baseline.md). The data is
//     generated when it is read; nothing can write VRAM in between (the GS is busy).
//   * BUSDIR (privileged) is not consulted.
#pragma once
#include "common/types.h"

namespace ps2::gs::transfer {

/// Called by gs::gp_write for TRXDIR (with the new value; the other registers are read back
/// through gs::gp_read).
void start(u64 trxdir);
/// Called by gs::gp_write for HWREG.
void hwreg(u64 data);

/// Local->host: true while data is left. read64 returns the next 64 bits (0 when none).
bool readback_pending();
u64 read64();

/// True while a host->local transfer expects more pixels.
bool host_to_local_active();
/// Pixels written to VRAM by transfers since reset (tests).
u64 pixels_written();

/// Transfer state for the determinism hash (ps2/state_hash.h): kStateWords u32 values.
inline constexpr u32 kStateWords = 20;
void serialize(u32 (&out)[kStateWords]);

void reset();

}  // namespace ps2::gs::transfer
