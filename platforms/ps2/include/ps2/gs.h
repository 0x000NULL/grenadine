// GS privileged registers as the EE sees them (M2.2: CSR vsync/hsync/field bits; the rest is
// plain storage until M2.3/M3 give them meaning).
//
//   0x12000000..0x120000FF  PMODE, SMODE1/2, SRFSH, SYNCH1/2, SYNCV, DISPFB1/2, DISPLAY1/2,
//                           EXTBUF, EXTDATA, EXTWRITE, BGCOLOR: 64-bit storage, one per 16 bytes.
//   0x12001000              CSR (bits from ps2sdk libgs.h GS_SET_CSR and ee/graph/src/graph.c):
//                             0 SIGNAL, 1 FINISH, 2 HSINT, 3 VSINT, 4 EDWINT: event bits, write 1
//                             to clear; 9 RESET (write 1: clears the event bits); 13 FIELD.
//                           HSINT and VSINT are functions of the virtual clock (ps2/clock.h): set
//                           once an H line / a VBLANK start has happened since the bit was last
//                           cleared (at reset: since cycle 0). FIELD is the parity of the number
//                           of VBLANK starts so far (it flips at every field of the interlaced
//                           NTSC frame). SIGNAL/FINISH/EDWINT are set only by csr_set_event (the
//                           GIF, M2.3). NFIELD, FIFO and the ID/REV bytes read 0.
//   0x12001010              IMR: storage (GsPutIMR / GsGetIMR use the same value).
//   0x12001020..0x120010FF  BUSDIR, SIGLBLID, ...: storage.
// The GS interrupt (INTC line 0 on an unmasked CSR event) is not raised yet.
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

/// Privileged register block 0x12000000..0x12001FFF. `width` in bytes.
u64 mmio_read(Ctx* ctx, u32 phys, u32 width);
void mmio_write(Ctx* ctx, u32 phys, u32 width, u64 value);

/// CSR as read at cycle `now`.
u64 csr_read(u64 now);
/// Sets SIGNAL/FINISH/EDWINT (callers: the GIF, M2.3).
void csr_set_event(u32 bits);

/// IMR (GsGetIMR / GsPutIMR).
u64 imr();
void set_imr(u64 value);

void reset();

}  // namespace ps2::gs
