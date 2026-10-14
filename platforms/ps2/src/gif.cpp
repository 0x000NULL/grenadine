// GIF PATH3 parser and GIF registers (ps2/gif.h).
#include "ps2/gif.h"

#include <cstdio>

#include "ps2/gs.h"
#include "ps2/timer.h"

namespace ps2::gif {

namespace {

constexpr u32 kCtrl = 0x10003000u;
constexpr u32 kMode = 0x10003010u;
constexpr u32 kTag0 = 0x10003040u;  // .. kTag3 = 0x10003070

struct Path3 {
    // Current primitive (valid while loops_left > 0).
    u32 nloop_left = 0;
    u32 nreg = 0;      // 1..16
    u32 flg = 0;
    u64 regs = 0;      // REGS field
    u32 reg_index = 0; // next descriptor within the loop
    u32 tag[4] = {};   // last GIFtag, GIF_TAG0..3
};

struct Gif {
    Path3 p;
    u32 ctrl = 0;
    u32 mode = 0;
    u64 tags = 0;
    u64 eops = 0;
    bool reserved_logged = false;
    // FIFO window: a 128-bit store arrives as two 64-bit halves (low first).
    u64 fifo_lo = 0;
    bool fifo_half = false;
};

Gif& G() {
    static Gif g;
    return g;
}

u32 descriptor(const Path3& p) { return static_cast<u32>(p.regs >> (4 * p.reg_index)) & 0xFu; }

/// Next descriptor; ends a loop after NREG of them.
void advance(Path3& p) {
    if (++p.reg_index == p.nreg) {
        p.reg_index = 0;
        --p.nloop_left;
    }
}

u32 packed(u32 desc, u64 lo, u64 hi) {
    const u32 w0 = static_cast<u32>(lo), w1 = static_cast<u32>(lo >> 32);
    const u32 w2 = static_cast<u32>(hi), w3 = static_cast<u32>(hi >> 32);
    switch (desc) {
    case 0x0:  // PRIM
        return gs::gp_write(gs::kRegPrim, lo & 0x7FFu);
    case 0x1: {  // RGBAQ: R, G, B, A in the low byte of each word; Q from the last ST
        const u64 rgba = (w0 & 0xFFu) | ((w1 & 0xFFu) << 8) | ((w2 & 0xFFu) << 16) | ((w3 & 0xFFu) << 24);
        return gs::gp_write(gs::kRegRgbaq, rgba | (static_cast<u64>(gs::packed_q()) << 32));
    }
    case 0x2:  // ST: S, T; the third word is the Q the next RGBAQ uses
        gs::set_packed_q(w2);
        return gs::gp_write(gs::kRegSt, lo);
    case 0x3:  // UV
        return gs::gp_write(gs::kRegUv, (w0 & 0x3FFFu) | (static_cast<u64>(w1 & 0x3FFFu) << 16));
    case 0x4:
    case 0xC: {  // XYZF2 / XYZF3: X, Y, Z = bits 68-91, F = bits 100-107
        const u64 v = (w0 & 0xFFFFu) | (static_cast<u64>(w1 & 0xFFFFu) << 16) |
                      (static_cast<u64>((w2 >> 4) & 0xFFFFFFu) << 32) | (static_cast<u64>((w3 >> 4) & 0xFFu) << 56);
        const bool adc = desc == 0xC || ((w3 >> 15) & 1u);
        return gs::gp_write(adc ? gs::kRegXyzf3 : gs::kRegXyzf2, v);
    }
    case 0x5:
    case 0xD: {  // XYZ2 / XYZ3: X, Y, Z = bits 64-95
        const u64 v = (w0 & 0xFFFFu) | (static_cast<u64>(w1 & 0xFFFFu) << 16) | (static_cast<u64>(w2) << 32);
        const bool adc = desc == 0xD || ((w3 >> 15) & 1u);
        return gs::gp_write(adc ? gs::kRegXyz3 : gs::kRegXyz2, v);
    }
    case 0x6: case 0x7: case 0x8: case 0x9:  // TEX0_1/2, CLAMP_1/2: the low 64 bits
        return gs::gp_write(desc, lo);
    case 0xA:  // FOG: F = bits 100-107 -> FOG bits 56-63
        return gs::gp_write(gs::kRegFog, static_cast<u64>((w3 >> 4) & 0xFFu) << 56);
    case 0xE:  // A+D
        return gs::gp_write(static_cast<u32>(hi & 0xFFu), lo);
    case 0xF:  // NOP
        return 0;
    default: {  // 0xB reserved
        Gif& g = G();
        if (!g.reserved_logged) {
            g.reserved_logged = true;
            std::fprintf(stderr, "gif: PACKED descriptor 0xB (reserved) dropped\n");
        }
        return 0;
    }
    }
}

u32 reglist(u32 desc, u64 v) {
    if (desc >= 0xE) return 0;  // A+D and NOP output nothing in REGLIST
    return gs::gp_write(desc, v);
}

void take_tag(Gif& g, u64 lo, u64 hi) {
    Path3& p = g.p;
    p.tag[0] = static_cast<u32>(lo);
    p.tag[1] = static_cast<u32>(lo >> 32);
    p.tag[2] = static_cast<u32>(hi);
    p.tag[3] = static_cast<u32>(hi >> 32);
    ++g.tags;
    if ((lo >> 15) & 1u) ++g.eops;
    p.nloop_left = static_cast<u32>(lo & 0x7FFFu);
    p.flg = static_cast<u32>(lo >> 58) & 3u;
    if (p.flg == 3) p.flg = kFlgImage;
    const u32 nreg = static_cast<u32>(lo >> 60) & 0xFu;
    p.nreg = nreg ? nreg : 16u;
    p.regs = hi;
    p.reg_index = 0;
}

}  // namespace

u32 path3_qword(u64 lo, u64 hi, bool is_dma_tag) {
    if (is_dma_tag) return 0;
    Gif& g = G();
    Path3& p = g.p;
    if (p.nloop_left == 0) {
        take_tag(g, lo, hi);
        // PRE: the tag's PRIM field goes to PRIM (PACKED only), when there is data to follow.
        if (p.nloop_left && p.flg == kFlgPacked && ((lo >> 46) & 1u)) return gs::gp_write(gs::kRegPrim, (lo >> 47) & 0x7FFu);
        return 0;
    }
    u32 events = 0;
    switch (p.flg) {
    case kFlgPacked:
        events |= packed(descriptor(p), lo, hi);
        advance(p);
        break;
    case kFlgReglist:
        events |= reglist(descriptor(p), lo);
        advance(p);
        if (p.nloop_left) {  // otherwise the high half is the padding of an odd NREG * NLOOP
            events |= reglist(descriptor(p), hi);
            advance(p);
        }
        break;
    default:  // IMAGE: one qword per loop, two HWREG writes
        events |= gs::gp_write(gs::kRegHwreg, lo);
        events |= gs::gp_write(gs::kRegHwreg, hi);
        --p.nloop_left;
        break;
    }
    return events;
}

u64 mmio_read(Ctx*, u32 phys, u32 width) {
    const Gif& g = G();
    const u32 reg = phys & ~0xFu;
    u64 v = 0;
    if (reg == kCtrl) v = g.ctrl & ~1u;  // RST reads 0
    else if (reg == kMode) v = g.mode;
    else if (reg >= kTag0 && reg <= kTag0 + 0x30) v = g.p.tag[(reg - kTag0) >> 4];
    v >>= 8 * (phys & 3u);
    return width >= 4 ? v : v & ((1ull << (8 * width)) - 1);
}

void mmio_write(Ctx*, u32 phys, u32 width, u64 value) {
    Gif& g = G();
    const u32 reg = phys & ~0xFu;
    if ((phys & 0xFu) != 0 || width < 4) return;  // registers are written as 32-bit words
    const u32 v = static_cast<u32>(value);
    if (reg == kCtrl) {
        if (v & 1u) {  // RST
            const u32 keep = v & ~1u;
            reset();
            G().ctrl = keep;
            return;
        }
        g.ctrl = v;
    } else if (reg == kMode) {
        g.mode = v;
    }
}

u64 fifo_read(Ctx*, u32, u32) { return 0; }

void fifo_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    Gif& g = G();
    if (width != 8) {
        static bool logged = false;
        if (logged) return;
        logged = true;
        std::fprintf(stderr, "gif: %u-byte write to the GIF FIFO at 0x%08x ignored (qword stores only)\n", width, phys);
        return;
    }
    if (!g.fifo_half) {
        g.fifo_lo = value;
        g.fifo_half = true;
        return;
    }
    g.fifo_half = false;
    gs::set_time(ctx->cycles);
    const u32 events = path3_qword(g.fifo_lo, value);
    if (events) {
        gs::raise_events(events);
        ctx->next_event = 0;  // a GS interrupt may now be pending
    }
}

bool in_primitive() { return G().p.nloop_left != 0; }
u64 tags_seen() { return G().tags; }
u64 eops_seen() { return G().eops; }

void reset() { G() = Gif{}; }

}  // namespace ps2::gif
