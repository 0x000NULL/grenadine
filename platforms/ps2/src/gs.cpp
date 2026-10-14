// GS privileged registers and the general register file (ps2/gs.h).
#include "ps2/gs.h"

#include <cstdio>

#include "ps2/clock.h"
#include "ps2/dmac.h"
#include "ps2/gs/draw.h"
#include "ps2/gs/local_memory.h"
#include "ps2/gs/texture.h"
#include "ps2/gs/transfer.h"
#include "ps2/timer.h"

namespace ps2::gs {

namespace {

constexpr u32 kBase = 0x12000000u;
constexpr u32 kCsr = 0x12001000u;
constexpr u32 kImr = 0x12001010u;
constexpr u32 kSiglblid = 0x12001080u;

constexpr u32 kEventBits = kCsrSignal | kCsrFinish | kCsrEdwint;

struct Gs {
    u64 regs[2][16] = {};   // [0] = 0x120000x0, [1] = 0x120010x0 (CSR/IMR/SIGLBLID slots unused)
    u32 events = 0;         // SIGNAL / FINISH / EDWINT
    u64 hsint_ack_line = 0; // HSINT set once hlines(now) > this
    u64 vsint_ack_field = 0;
    u64 imr = 0;
    u64 siglblid = 0;
    u64 gp[kGpRegs] = {};
    u32 q = 0;              // internal Q (PACKED ST -> RGBAQ)
    u64 kicks = 0;
    u64 hwregs = 0;
    bool unknown_logged[256] = {};  // by address, log once each
    bool signal_stall_logged = false;
};

Gs& G() {
    static Gs g;
    return g;
}

u64* slot(u32 phys) {
    const u32 off = phys - kBase;
    const u32 bank = (off >> 12) & 1u;
    const u32 idx = (off >> 4) & 15u;
    if ((off & 0xF00u) != 0) return nullptr;  // outside the 16 registers of a bank
    return &G().regs[bank][idx];
}

u64 narrow(u64 v, u32 byte, u32 width) {
    v >>= 8 * byte;
    return width >= 8 ? v : v & ((1ull << (8 * width)) - 1);
}

/// Addresses ps2sdk's gs_gp.h names (the GS general registers).
bool known_gp(u32 a) {
    if (a <= 0x0A) return true;  // PRIM .. FOG
    switch (a) {
    case 0x0C: case 0x0D:                                                  // XYZF3, XYZ3
    case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19:      // TEX1/TEX2/XYOFFSET
    case 0x1A: case 0x1B: case 0x1C: case 0x22:                            // PRMODECONT..SCANMSK
    case 0x34: case 0x35: case 0x36: case 0x37: case 0x3B: case 0x3D: case 0x3F:
        return true;
    default:
        break;
    }
    if (a >= 0x40 && a <= 0x54) return true;  // SCISSOR .. HWREG
    return a == kRegSignal || a == kRegFinish || a == kRegLabel;
}

/// SIGID/LBLID update: (old & ~mask) | (id & mask), ID = bits 0-31, IDMSK = bits 32-63.
u32 masked_update(u32 old, u64 value) {
    const u32 id = static_cast<u32>(value);
    const u32 mask = static_cast<u32>(value >> 32);
    return (old & ~mask) | (id & mask);
}

}  // namespace

u64 csr_read(u64 now) {
    const Gs& g = G();
    u64 v = g.events;
    if (clock::hlines(now) > g.hsint_ack_line) v |= kCsrHsint;
    const u64 fields = clock::vblank_starts(now);
    if (fields > g.vsint_ack_field) v |= kCsrVsint;
    if (fields & 1u) v |= kCsrField;
    return v;
}

void raise_events(u32 bits) {
    Gs& g = G();
    bits &= kEventBits;
    if (!bits) return;
    const u32 newly = bits & ~g.events;
    g.events |= bits;
    // IMR bits 8.. mask CSR bits 0.. one to one (SIGMSK, FINISHMSK, HSMSK, VSMSK, EDWMSK).
    const u32 unmasked = newly & ~static_cast<u32>(g.imr >> 8);
    if (unmasked) hw::intc_raise(hw::kIntcGs);
}

u64 imr() { return G().imr; }
void set_imr(u64 value) { G().imr = value; }
u64 siglblid() { return G().siglblid; }
u64 priv_reg(u32 index) { return index < 16 ? G().regs[0][index] : 0; }

u32 gp_write(u32 addr, u64 value) {
    Gs& g = G();
    addr &= 0xFFu;
    if (addr == kRegNop) return 0;
    if (addr >= kGpRegs || !known_gp(addr)) {
        if (!g.unknown_logged[addr]) {
            g.unknown_logged[addr] = true;
            std::fprintf(stderr, "gs: write to unknown GS register 0x%02x (dropped)\n", addr);
        }
        return 0;
    }
    g.gp[addr] = value;
    switch (addr) {
    case kRegPrim:  // restarts primitive assembly
        draw_kick(addr, value);
        return 0;
    case kRegXyz2:
    case kRegXyzf2:
        ++g.kicks;
        draw_kick(addr, value);
        return 0;
    case kRegXyz3:
    case kRegXyzf3:
        draw_kick(addr, value);
        return 0;
    case kRegTex0_1:  // TEX0_1/2: the CLUT buffer loads here, per CLD
    case kRegTex0_1 + 1:
        texture_tex0_written(value);
        return 0;
    case 0x16:  // TEX2_1/2: TEX0 fields PSM, CBP, CPSM, CSM, CSA, CLD
    case 0x17: {
        constexpr u64 kMask = 0xFFFFFFE003F00000ull;
        u64& tex0 = g.gp[kRegTex0_1 + (addr - 0x16)];
        tex0 = (tex0 & ~kMask) | (value & kMask);
        texture_tex0_written(tex0);
        return 0;
    }
    case kRegTrxdir:
        transfer::start(value);
        return 0;
    case kRegHwreg:
        ++g.hwregs;
        transfer::hwreg(value);
        return 0;
    case kRegSignal: {
        if ((g.events & kCsrSignal) && !g.signal_stall_logged) {
            g.signal_stall_logged = true;
            std::fprintf(stderr, "gs: SIGNAL while CSR.SIGNAL is set (the GS would stall until it is cleared); applied at once\n");
        }
        const u32 sig = masked_update(static_cast<u32>(g.siglblid), value);
        g.siglblid = (g.siglblid & 0xFFFFFFFF00000000ull) | sig;
        return kCsrSignal;
    }
    case kRegFinish:
        return kCsrFinish;
    case kRegLabel: {
        const u32 lbl = masked_update(static_cast<u32>(g.siglblid >> 32), value);
        g.siglblid = (g.siglblid & 0xFFFFFFFFull) | (static_cast<u64>(lbl) << 32);
        return 0;
    }
    default:
        return 0;
    }
}

u64 gp_read(u32 addr) { return addr < kGpRegs ? G().gp[addr] : 0; }
u32 packed_q() { return G().q; }
void set_packed_q(u32 q) { G().q = q; }
u64 vertex_kicks() { return G().kicks; }
u64 hwreg_writes() { return G().hwregs; }

u64 mmio_read(Ctx* ctx, u32 phys, u32 width) {
    const u32 byte = phys & 7u;
    const u32 reg = phys & ~7u;
    if (reg == kCsr) {
        dmac::sync(ctx->cycles);  // a FINISH/SIGNAL due from a completed GIF transfer
        return narrow(csr_read(ctx->cycles), byte, width);
    }
    if (reg == kImr) return narrow(G().imr, byte, width);
    if (reg == kSiglblid) return narrow(G().siglblid, byte, width);
    if (u64* p = slot(phys)) return (phys & 8u) ? 0 : narrow(*p, byte, width);
    return 0;
}

void mmio_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    Gs& g = G();
    const u32 byte = phys & 7u;
    const u32 reg = phys & ~7u;
    if (reg == kCsr) {
        if (byte != 0) return;
        dmac::sync(ctx->cycles);  // an event due before this write is cleared by it, not after
        const u32 v = static_cast<u32>(value);
        if (v & kCsrReset) g.events = 0;
        g.events &= ~(v & kEventBits);
        if (v & kCsrHsint) g.hsint_ack_line = clock::hlines(ctx->cycles);
        if (v & kCsrVsint) g.vsint_ack_field = clock::vblank_starts(ctx->cycles);
        return;
    }
    u64* p = reg == kImr ? &g.imr : reg == kSiglblid ? &g.siglblid : slot(phys);
    if (!p || (phys & 8u)) return;
    const u64 mask = (width >= 8 ? ~0ull : ((1ull << (8 * width)) - 1)) << (8 * byte);
    *p = (*p & ~mask) | ((value << (8 * byte)) & mask);
}

void reset() {
    G() = Gs{};
    vram_reset();
    transfer::reset();
    draw_reset();
}

}  // namespace ps2::gs
