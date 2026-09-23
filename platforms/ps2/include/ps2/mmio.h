// EE MMIO dispatcher (physical 0x10000000..0x1FBFFFFF). Called from the runtime's mem helpers
// (recomp/mem.h) for anything outside RAM / scratchpad. Table-driven so TIMER/DMAC/GIF/INTC
// slot in beside the M0 devices without rewriting the entry points.
//
// M0 devices:
//   0x1000F180  SIO TX      byte writes append to a line buffer flushed to the SIO sink on '\n'
//                           and by mmio_flush. Wider writes take the low byte.
//   0x1000FFF0  debug exit  32-bit write: ctx->exit_code = value, ctx->exited = true, flush SIO.
// M1.2 devices (state and semantics in ps2/sif.h):
//   0x1000C000..0x1000CBFF  DMAC channels 5/6/7 (SIF0/SIF1/SIF2)
//   0x1000E000..0x1000E0FF  DMAC control (D_CTRL, D_STAT, D_PCR, ...)
//   0x1000F200..0x1000F26F  SIF registers (MSCOM, SMCOM, MSFLG, SMFLG, CTRL, BD6)
// M1.15: VU memory as plain storage in Ctx (ps2tek memory map):
//   0x11000000..0x11003FFF  VU0 code memory, 4 KB (Ctx::vu0_micro), repeats every 4 KB
//   0x11004000..0x11007FFF  VU0 data memory, 4 KB (Ctx::vu0_mem), repeats every 4 KB
//   0x11008000..0x1100BFFF  VU1 code memory, 16 KB (Ctx::vu1_micro)
//   0x1100C000..0x1100FFFF  VU1 data memory, 16 KB (Ctx::vu1_mem)
// M2.2 (ps2/timer.h, ps2/gs.h):
//   0x10000000..0x10001FFF  TIMER0-3 (COUNT/MODE/COMP/HOLD), lazily driven by the virtual clock
//   0x1000F000..0x1000F01F  INTC I_STAT / I_MASK
//   0x12000000..0x12001FFF  GS privileged registers (CSR vsync/hsync/field bits; the rest storage)
// M2.3 (ps2/dmac.h, ps2/gif.h, ps2/vif.h, ps2/gs.h):
//   0x10008000..0x1000B7FF  DMAC channels 0-4 (VIF0, VIF1, GIF, IPU_FROM, IPU_TO)
//   0x1000D000..0x1000D7FF  DMAC channels 8/9 (SPR_FROM, SPR_TO)
//   0x1000E000..0x1000E0FF  DMAC control: ps2/dmac.h fronts ps2/sif.h (D_STAT merged)
//   0x1000F500..0x1000F5FF  D_ENABLER / D_ENABLEW (storage)
//   0x10003000..0x100037FF  GIF registers; 0x10006000..0x10006FFF GIF FIFO (PATH3 parser)
//   0x10003C00..0x10003FFF  VIF1 registers (storage)
//   GS privileged: + IMR, SIGLBLID, SIGNAL/FINISH events from the GIF, GS interrupt (INTC 0)
// Anything else: read 0, write ignored, one stderr line per (address, direction).
#pragma once
#include <cstddef>

#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2 {

using recomp::rt::Ctx;

u8 mmio_read8(Ctx* ctx, u32 phys);
u16 mmio_read16(Ctx* ctx, u32 phys);
u32 mmio_read32(Ctx* ctx, u32 phys);
u64 mmio_read64(Ctx* ctx, u32 phys);

void mmio_write8(Ctx* ctx, u32 phys, u8 value);
void mmio_write16(Ctx* ctx, u32 phys, u16 value);
void mmio_write32(Ctx* ctx, u32 phys, u32 value);
void mmio_write64(Ctx* ctx, u32 phys, u64 value);

/// Flushes any partial SIO line to the sink. Called on exit and by main_stub before return.
void mmio_flush(Ctx* ctx);

/// Where SIO output goes. The default (and what `nullptr` restores) writes to stdout with
/// fwrite. Tests install a capturing sink.
using SioSink = void (*)(const char* bytes, std::size_t len);
void mmio_set_sio_sink(SioSink sink);

/// Appends bytes to the same line buffer as SIO TX (flushed to the sink on '\n'), so console
/// output from the HLE IOP (fileio writes to fd 1/2, ps2/sif.h) and from SIO stays in order.
void mmio_console_write(const char* bytes, std::size_t len);

}  // namespace ps2
