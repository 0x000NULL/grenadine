// GS as the EE sees it: the privileged registers (M2.2 vsync bits, M2.3 storage + events) and
// the general register file the GIF writes (M2.3). No rasterisation: that is M3's software GS,
// and the register file below is its interface (gp_write is the one entry point every GIF write
// goes through; M3 hooks vertex kicks on XYZ2/XYZF2, transfers on HWREG and the rest there).
//
// Privileged registers (ps2tek "GS"; 64-bit, one per 16 bytes):
//   0x12000000..0x120000F0  PMODE, SMODE1, SMODE2, SRFSH, SYNCH1, SYNCH2, SYNCV, DISPFB1,
//                           DISPLAY1, DISPFB2, DISPLAY2, EXTBUF, EXTDATA, EXTWRITE, BGCOLOR:
//                           storage.
//   0x12001000  CSR  0 SIGNAL, 1 FINISH, 2 HSINT, 3 VSINT, 4 EDWINT: event bits, write 1 to
//                    clear; 9 RESET (write 1: clears the event bits); 13 FIELD. HSINT/VSINT are
//                    functions of the virtual clock (set once a scanline of the field / a
//                    VBLANK start happened since last cleared, ps2/clock.h gs_hsints; at reset:
//                    since cycle 0), FIELD is the parity of the VBLANK count. SIGNAL/FINISH/EDWINT are set by raise_events (GIF writes to
//                    SIGNAL/FINISH, applied at the DMA's completion cycle). NFIELD, FIFO and the
//                    ID/REV bytes read 0. A CSR read first syncs the DMAC (ps2/dmac.h), so a
//                    FINISH poll sees the event at the completion cycle.
//   0x12001010  IMR  storage (GsPutIMR/GsGetIMR); 0xFF00 (all masked) after reset; bits 8 SIGMSK, 9 FINISHMSK, 10 HSMSK,
//                    11 VSMSK, 12 EDWMSK: 1 = masked.
//   0x12001040  BUSDIR storage.
//   0x12001080  SIGLBLID  bits 0-31 SIGID, 32-63 LBLID; set by SIGNAL/LABEL, storage otherwise.
//   Other offsets in the two 16-register banks: storage.
// GS interrupt (INTC line 0): raise_events() raises it when it sets a SIGNAL/FINISH/EDWINT bit
// whose IMR mask bit is 0 (edge at the event). HSINT and VSINT raise it too (M3.5c, DECISIONS #23
// amended) with level semantics behind the INTC latch: the line rises when the bit is set and its
// IMR mask bit (HSMSK 10, VSMSK 11) is clear - at the event, or when the mask is lifted while the
// bit is still set (gsKit's hires code unmasks HSINT long after the first scanline and needs it) -
// and only once per bit until the guest clears it. irq_next_cycle() feeds hw::next_event() /
// next_line_event(0) (kNever while both are masked or pending), irq_sync(now) (from hw::sync, CSR and IMR writes) raises them. The
// CSR HSINT bit follows the same lines: one per scanline of the field counted from the VBLANK
// start (clock.h), so gsKit's `hsync_count` (reset by VSINT) is the CRTC scanline.
//
// GS busy time (M3.5c): rasterising costs virtual time. Each drawing kick that produced pixels
// keeps the GS busy for kPrimSetupCycles + pixels / kPixelsPerCycle EE cycles starting when the
// GS is free (busy_until()) and the data has arrived (set_time(): the DMAC and the FIFO window
// tell the cycle they are delivering at). The DMAC completes a GIF transfer no earlier than
// busy_until() after its walk, so CIS/STR and the FINISH/SIGNAL events it carries lag the
// drawing they follow, like a GIF whose FIFO is back-pressured by a busy GS. The model is
// deliberately flat: no FIFO depth, no per-vertex cost, textured = untextured.
//
// General registers (address 0x00..0x7F, ps2sdk gs_gp.h): stored as written, 64 bits each.
// SIGNAL (0x60): SIGID = (SIGID & ~IDMSK) | (ID & IDMSK) with ID = bits 0-31, IDMSK = 32-63,
// and CSR.SIGNAL. A SIGNAL while CSR.SIGNAL is still set would stall the GS until the CPU clears
// it; here it is applied at once (logged once). FINISH (0x61): CSR.FINISH (drawing is instant).
// LABEL (0x62): LBLID = (LBLID & ~IDMSK) | (ID & IDMSK), no event. NOP (0x7F) is dropped
// silently; any address ps2sdk's gs_gp.h does not name is dropped and logged once.
//
// M3.4 attaches the software GS here: TRXDIR starts a transfer and HWREG feeds it
// (ps2/gs/transfer.h, VRAM in ps2/gs/local_memory.h); XYZ2/XYZF2/XYZ3/XYZF3 call the rasterizer
// entry point gs::draw_kick (ps2/gs/draw.h; M3.5a, untextured); the display circuits read the
// privileged registers through priv_reg (ps2/gs/display.h). reset() also clears VRAM and the
// transfer state.
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::gs {

using recomp::rt::Ctx;

inline constexpr u32 kCsrSignal = 1u << 0;
inline constexpr u32 kCsrFinish = 1u << 1;
inline constexpr u32 kCsrHsint = 1u << 2;
inline constexpr u32 kCsrVsint = 1u << 3;
inline constexpr u32 kCsrEdwint = 1u << 4;
inline constexpr u32 kCsrReset = 1u << 9;
inline constexpr u32 kCsrField = 1u << 13;

// General register addresses (ps2sdk gs_gp.h names).
inline constexpr u32 kRegPrim = 0x00, kRegRgbaq = 0x01, kRegSt = 0x02, kRegUv = 0x03, kRegXyzf2 = 0x04,
                     kRegXyz2 = 0x05, kRegTex0_1 = 0x06, kRegFog = 0x0A, kRegXyzf3 = 0x0C, kRegXyz3 = 0x0D,
                     kRegBitbltbuf = 0x50, kRegTrxpos = 0x51, kRegTrxreg = 0x52, kRegTrxdir = 0x53,
                     kRegHwreg = 0x54, kRegSignal = 0x60, kRegFinish = 0x61, kRegLabel = 0x62, kRegNop = 0x7F;
inline constexpr u32 kGpRegs = 0x80;

/// Privileged register block 0x12000000..0x12001FFF. `width` in bytes.
u64 mmio_read(Ctx* ctx, u32 phys, u32 width);
void mmio_write(Ctx* ctx, u32 phys, u32 width, u64 value);

/// CSR as read at cycle `now` (no DMAC sync; mmio_read does that).
u64 csr_read(u64 now);
/// Sets SIGNAL/FINISH/EDWINT in CSR and raises INTC line 0 for the unmasked ones.
void raise_events(u32 bits);
/// Old name of raise_events (M2.2).
inline void csr_set_event(u32 bits) { raise_events(bits); }

/// IMR (GsGetIMR / GsPutIMR).
u64 imr();
/// `now` (EE cycle, 0 = unknown) first raises the HSINT/VSINT edges due under the old mask.
void set_imr(u64 value, u64 now = 0);
/// HSINT/VSINT -> INTC line 0 (see above): raises the edges due by `now`; the cycle of the next
/// one the current IMR lets through (clock::kNever if none).
void irq_sync(u64 now);
u64 irq_next_cycle();
/// SetGsCrt(interlace, mode, ffmd) at EE cycle `now`: SMODE2 INT/FFMD and the video timing.
void set_crt(u64 now, u32 interlace, u32 mode, u32 ffmd);
/// The EE cycle of the GIF data that is about to be applied (DMAC start, FIFO write).
void set_time(u64 now);
/// The EE cycle at which the GS has finished everything drawn so far.
u64 busy_until();
/// SIGLBLID.
u64 siglblid();
/// Privileged register `index` of bank 0 (0x12000000 + 16 * index: 0 PMODE, 1 SMODE1, 2 SMODE2,
/// 7 DISPFB1, 8 DISPLAY1, 9 DISPFB2, 10 DISPLAY2, 14 BGCOLOR, ...), as stored; 0 for index > 15.
u64 priv_reg(u32 index);

/// Writes general register `addr` (0x00..0x7F). Returns the CSR event bits the write raises
/// (kCsrSignal / kCsrFinish); the caller applies them with raise_events when they take effect.
u32 gp_write(u32 addr, u64 value);
/// Last value written to general register `addr` (0 if never written or out of range).
u64 gp_read(u32 addr);
/// The internal Q that a PACKED ST write sets and a PACKED RGBAQ write uses (float bits).
u32 packed_q();
void set_packed_q(u32 q);

/// Statistics for tests and M3: vertex kicks (XYZ2/XYZF2 writes), HWREG writes.
u64 vertex_kicks();
u64 hwreg_writes();

void reset();

}  // namespace ps2::gs
