#include "ps2/mmio.h"

#include "ps2/dmac.h"
#include "ps2/gif.h"
#include "ps2/gs.h"
#include "ps2/sif.h"
#include "ps2/timer.h"
#include "ps2/vif.h"

#include <cstdio>
#include <string>
#include <unordered_set>

namespace ps2 {

namespace {

// ------------------------------------------------------------------------------- devices
// A device claims a physical range and answers reads/writes of 1/2/4/8 bytes. `width` is the
// access size in bytes; reads return the value zero-extended to 64 bits.
struct Device {
    u32 base;
    u32 size;
    const char* name;
    u64 (*read)(Ctx* ctx, u32 phys, u32 width);
    void (*write)(Ctx* ctx, u32 phys, u32 width, u64 value);
};

// SIO ------------------------------------------------------------------------------------
constexpr u32 kSioBase = 0x1000F100u;
constexpr u32 kSioSize = 0x100u;
constexpr u32 kSioTx = 0x1000F180u;

void sio_stdout_sink(const char* bytes, std::size_t len) {
    if (len) std::fwrite(bytes, 1, len, stdout);
}

SioSink g_sio_sink = sio_stdout_sink;
std::string g_sio_line;

void sio_flush() {
    if (g_sio_line.empty()) return;
    g_sio_sink(g_sio_line.data(), g_sio_line.size());
    g_sio_line.clear();
}

u64 sio_read(Ctx*, u32, u32) { return 0; }

void sio_write(Ctx*, u32 phys, u32, u64 value) {
    if (phys != kSioTx) return;  // control/status registers: accepted, no effect at M0
    const char c = static_cast<char>(value & 0xFF);
    g_sio_line.push_back(c);
    if (c == '\n') sio_flush();
}

// Debug exit -----------------------------------------------------------------------------
constexpr u32 kDebugExit = 0x1000FFF0u;

u64 debug_exit_read(Ctx*, u32, u32) { return 0; }

void debug_exit_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    if (phys != kDebugExit || width != 4) return;
    ctx->exit_code = static_cast<int>(static_cast<u32>(value));
    ctx->exited = true;
    sio_flush();
}

// VU memory ------------------------------------------------------------------------------
// EE view of the VU memories (ps2tek memory map): 0x11000000 VU0 code 4 KB, 0x11004000 VU0 data
// 4 KB, 0x11008000 VU1 code 16 KB, 0x1100C000 VU1 data 16 KB. Each VU0 memory repeats every 4 KB
// through its 16 KB window (0x11000000-0x11003FFF, 0x11004000-0x11007FFF). Plain little-endian
// storage in Ctx; VU0 data is the same Ctx::vu0_mem the COP2 macro ops (VLQI/VSQI/VILWR/...) use.
// Accesses are 1/2/4/8 bytes (lq/sq arrive as two 8-byte halves, mem.h).
constexpr u32 kVuMemBase = 0x11000000u;
constexpr u32 kVuMemSize = 0x10000u;

u8* vu_mem_ptr(Ctx* ctx, u32 phys) {
    const u32 off = phys - kVuMemBase;
    switch (off >> 14) {
    case 0: return ctx->vu0_micro + (off & 0xFFFu);
    case 1: return ctx->vu0_mem + (off & 0xFFFu);
    case 2: return ctx->vu1_micro + (off & 0x3FFFu);
    default: return ctx->vu1_mem + (off & 0x3FFFu);
    }
}

// Byte by byte so an unaligned access that crosses a mirror or window edge wraps like the
// address decode instead of running past the buffer.
u64 vu_mem_read(Ctx* ctx, u32 phys, u32 width) {
    u64 v = 0;
    for (u32 i = 0; i < width; ++i) v |= static_cast<u64>(*vu_mem_ptr(ctx, phys + i)) << (8 * i);
    return v;
}

void vu_mem_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    for (u32 i = 0; i < width; ++i) *vu_mem_ptr(ctx, phys + i) = static_cast<u8>(value >> (8 * i));
}

// Table ----------------------------------------------------------------------------------
// Ranges must not overlap; first match wins.
constexpr Device kDevices[] = {
    // TIMER0-3 and INTC (ps2/timer.h), GS privileged registers (ps2/gs.h); M2.2.
    {0x10000000u, 0x2000u, "TIMER", hw::timer_read, hw::timer_write},
    {0x1000F000u, 0x0020u, "INTC", hw::intc_read, hw::intc_write},
    {0x12000000u, 0x2000u, "GS_PRIV", gs::mmio_read, gs::mmio_write},
    {kSioBase, kSioSize, "SIO", sio_read, sio_write},
    {kDebugExit, 0x10u, "DEBUG_EXIT", debug_exit_read, debug_exit_write},
    // DMAC channels 0-4 and 8/9, GIF, VIF1, GIF FIFO (ps2/dmac.h, ps2/gif.h, ps2/vif.h); M2.3.
    {0x10008000u, 0x3800u, "DMAC", dmac::chan_read, dmac::chan_write},
    {0x1000D000u, 0x0800u, "DMAC_SPR", dmac::chan_read, dmac::chan_write},
    {0x1000F500u, 0x0100u, "DMAC_ENABLE", dmac::enable_read, dmac::enable_write},
    {0x10003000u, 0x0800u, "GIF", gif::mmio_read, gif::mmio_write},
    {0x10003C00u, 0x0400u, "VIF1", vif::vif1_read, vif::vif1_write},
    {0x10006000u, 0x1000u, "GIF_FIFO", gif::fifo_read, gif::fifo_write},
    // SIF + DMAC channels 5/6/7 (ps2/sif.h owns the state). The DMAC control block goes through
    // ps2/dmac.h, which forwards to ps2/sif.h and merges the other channels' D_STAT bits.
    {0x1000C000u, 0x0C00u, "DMAC_SIF", sif::mmio_read, sif::mmio_write},
    {0x1000E000u, 0x0100u, "DMAC_CTRL", dmac::ctrl_read, dmac::ctrl_write},
    {0x1000F200u, 0x0070u, "SIF", sif::mmio_read, sif::mmio_write},
    {kVuMemBase, kVuMemSize, "VU_MEM", vu_mem_read, vu_mem_write},
};

const Device* find_device(u32 phys) {
    for (const Device& d : kDevices) {
        if (phys - d.base < d.size) return &d;
    }
    return nullptr;
}

void log_unhandled(u32 phys, bool write) {
    static std::unordered_set<u64> seen;
    const u64 key = (static_cast<u64>(write) << 32) | phys;
    if (!seen.insert(key).second) return;
    std::fprintf(stderr, "recomp: unhandled mmio %s 0x%08x\n", write ? "write" : "read", phys);
}

u64 dispatch_read(Ctx* ctx, u32 phys, u32 width) {
    if (const Device* d = find_device(phys)) return d->read(ctx, phys, width);
    log_unhandled(phys, false);
    return 0;
}

void dispatch_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    if (const Device* d = find_device(phys)) {
        d->write(ctx, phys, width, value);
        return;
    }
    log_unhandled(phys, true);
}

}  // namespace

u8 mmio_read8(Ctx* ctx, u32 phys) { return static_cast<u8>(dispatch_read(ctx, phys, 1)); }
u16 mmio_read16(Ctx* ctx, u32 phys) { return static_cast<u16>(dispatch_read(ctx, phys, 2)); }
u32 mmio_read32(Ctx* ctx, u32 phys) { return static_cast<u32>(dispatch_read(ctx, phys, 4)); }
u64 mmio_read64(Ctx* ctx, u32 phys) { return dispatch_read(ctx, phys, 8); }

void mmio_write8(Ctx* ctx, u32 phys, u8 value) { dispatch_write(ctx, phys, 1, value); }
void mmio_write16(Ctx* ctx, u32 phys, u16 value) { dispatch_write(ctx, phys, 2, value); }
void mmio_write32(Ctx* ctx, u32 phys, u32 value) { dispatch_write(ctx, phys, 4, value); }
void mmio_write64(Ctx* ctx, u32 phys, u64 value) { dispatch_write(ctx, phys, 8, value); }

void mmio_flush(Ctx*) { sio_flush(); }

void mmio_set_sio_sink(SioSink sink) { g_sio_sink = sink ? sink : sio_stdout_sink; }

void mmio_console_write(const char* bytes, std::size_t len) {
    for (std::size_t i = 0; i < len; ++i) {
        g_sio_line.push_back(bytes[i]);
        if (bytes[i] == '\n') sio_flush();
    }
}

}  // namespace ps2
