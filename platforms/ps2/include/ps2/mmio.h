// EE MMIO dispatcher (physical 0x10000000..0x1FBFFFFF). Called from the runtime's mem helpers
// (recomp/mem.h) for anything outside RAM / scratchpad. Table-driven so TIMER/DMAC/GIF/INTC
// slot in beside the M0 devices without rewriting the entry points.
//
// M0 devices:
//   0x1000F180  SIO TX      byte writes append to a line buffer flushed to the SIO sink on '\n'
//                           and by mmio_flush. Wider writes take the low byte.
//   0x1000FFF0  debug exit  32-bit write: ctx->exit_code = value, ctx->exited = true, flush SIO.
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

}  // namespace ps2
