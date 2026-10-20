// EE DMAC channels 0-4/8/9, D_STAT merge, CPCOND0 and completion events (ps2/dmac.h).
#include "ps2/dmac.h"

#include <cstdio>
#include <cstring>

#include "ps2/clock.h"
#include "ps2/gif.h"
#include "ps2/gs.h"
#include "ps2/sif.h"
#include "recomp/mem.h"

namespace ps2::dmac {

namespace {

using recomp::rt::kRamSize;
using recomp::rt::kSprSize;

constexpr u32 kDStat = 0x1000E010u;
constexpr u32 kDPcr = 0x1000E020u;
constexpr u32 kDEnableR = 0x1000F520u;
constexpr u32 kDEnableW = 0x1000F590u;
constexpr u32 kSifChannels = 0xE0u;  // 5, 6, 7: CIS owned by ps2/sif.h
constexpr u32 kCisMask = 0x3FFu;

/// Register block base per channel (0 = channel not in this module).
constexpr u32 kBase[kChannels] = {0x10008000u, 0x10009000u, 0x1000A000u, 0x1000B000u, 0x1000B400u,
                                  0,           0,           0,           0x1000D000u, 0x1000D400u};
const char* const kName[kChannels] = {"VIF0", "VIF1", "GIF", "IPU_FROM", "IPU_TO", "SIF0", "SIF1", "SIF2",
                                      "SPR_FROM", "SPR_TO"};

struct Chan {
    u32 chcr = 0, madr = 0, qwc = 0, tadr = 0, asr[2] = {}, sadr = 0;
    bool busy = false;   // a transfer whose completion is scheduled
    u64 done_at = 0;
    u32 gs_events = 0;   // CSR events the GIF saw, applied at completion
};

struct Dmac {
    Chan ch[kChannels];
    u32 cis = 0;          // CIS bits of this module's channels
    u32 enablew = 0;
    bool logged[kChannels][8] = {};
    bool addr_logged = false;
};

Dmac& D() {
    static Dmac d;
    return d;
}

void log_once(int n, int what, const char* msg) {
    Dmac& d = D();
    if (d.logged[n][what]) return;
    d.logged[n][what] = true;
    std::fprintf(stderr, "dmac: channel %d (%s): %s\n", n, kName[n], msg);
}

int channel_of(u32 phys, u32* off) {
    for (int n = 0; n < kChannels; ++n) {
        if (kBase[n] && phys - kBase[n] < 0x400u) {
            *off = phys - kBase[n];
            return n;
        }
    }
    return -1;
}

u64 narrow(u64 v, u32 byte, u32 width) {
    v >>= 8 * byte;
    return width >= 8 ? v : v & ((1ull << (8 * width)) - 1);
}

u32 merge32(u32 old, u32 byte, u32 width, u64 value) {
    const u64 mask = (width >= 4 ? 0xFFFFFFFFull : ((1ull << (8 * width)) - 1)) << (8 * byte);
    return static_cast<u32>((old & ~mask) | ((value << (8 * byte)) & mask));
}

// ------------------------------------------------------------------------ memory
/// Host pointer to the qword at DMAC address `addr` (bit 31 = scratchpad), nullptr if the
/// address is neither RAM nor scratchpad.
u8* qword_ptr(Ctx* ctx, u32 addr) {
    if (addr & 0x80000000u) return ctx->spr + (addr & (kSprSize - 1) & ~0xFu);
    // Bits 29-30 are not decoded (PCSX2's dmaGetAddr masks with 0x1FFFFFF0): 0x2xxxxxxx is RAM,
    // 0x3xxxxxxx (a UCAB virtual address) lands on 0x1xxxxxxx, which is not RAM.
    const u32 phys = addr & 0x1FFFFFF0u;
    if (phys < 0x10000000u) return ctx->ram + (phys & (kRamSize - 1));
    if (!D().addr_logged) {
        D().addr_logged = true;
        std::fprintf(stderr,
                     "dmac: address 0x%08x is neither RAM nor scratchpad (reads 0, writes dropped; logged once)%s\n",
                     addr,
                     (addr >> 28) == 3u ? "; UCAB virtual address: the DMAC takes physical ones" : "");
    }
    return nullptr;
}

void read_qword(Ctx* ctx, u32 addr, u64* lo, u64* hi) {
    const u8* p = qword_ptr(ctx, addr);
    if (!p) {
        *lo = *hi = 0;
        return;
    }
    std::memcpy(lo, p, 8);
    std::memcpy(hi, p + 8, 8);
}

void write_qword(Ctx* ctx, u32 addr, u64 lo, u64 hi) {
    u8* p = qword_ptr(ctx, addr);
    if (!p) return;
    std::memcpy(p, &lo, 8);
    std::memcpy(p + 8, &hi, 8);
}

// ------------------------------------------------------------------------ transfers
/// Hands one source qword to channel n's device.
void deliver(Ctx* ctx, int n, Chan& c, u64 lo, u64 hi, bool is_tag) {
    switch (n) {
    case kChGif:
        c.gs_events |= gif::path3_qword(lo, hi, is_tag);
        break;
    case kChSprTo:
        write_qword(ctx, 0x80000000u | c.sadr, lo, hi);
        c.sadr = (c.sadr + 16u) & (kSprSize - 1);
        break;
    default:  // VIF0, VIF1, IPU_TO
        log_once(n, 0, "payload walked and discarded (not modelled before M5)");
        break;
    }
}

/// Transfers QWC qwords from MADR to the device. Returns the qwords moved.
u64 source_data(Ctx* ctx, int n, Chan& c) {
    const u64 q = c.qwc;
    for (u64 i = 0; i < q; ++i) {
        u64 lo, hi;
        read_qword(ctx, c.madr, &lo, &hi);
        deliver(ctx, n, c, lo, hi, false);
        c.madr += 16u;
    }
    c.qwc = 0;
    return q;
}

u32 tag_id(u32 tag_hi16) { return (tag_hi16 >> 12) & 7u; }  // bits 28-30 of the tag, from CHCR.TAG

/// Source chain walk. Returns the qwords moved (data + tags).
u64 source_chain(Ctx* ctx, int n, Chan& c) {
    u64 moved = 0;
    const bool tie = (c.chcr & kChcrTie) != 0;
    u32 asp = (c.chcr >> 4) & 3u;
    if (c.qwc) {  // resume: CHCR.TAG is the last tag read (ps2tek)
        moved += source_data(ctx, n, c);
        const u32 tag = c.chcr >> 16;
        const u32 id = tag_id(tag);
        if (id == kTagRefe || id == kTagEnd || (tie && (tag & 0x8000u))) return moved;
    }
    for (u32 tags = 0;; ++tags) {
        if (tags == kMaxChainTags) {
            log_once(n, 1, "source chain exceeded the tag limit; transfer ended there");
            break;
        }
        u64 lo, hi;
        read_qword(ctx, c.tadr, &lo, &hi);
        ++moved;
        c.chcr = (c.chcr & 0xFFFFu) | (static_cast<u32>(lo) & 0xFFFF0000u);
        if (c.chcr & kChcrTte) deliver(ctx, n, c, lo, hi, true);
        const u32 qwc = static_cast<u32>(lo) & 0xFFFFu;
        const u32 id = (static_cast<u32>(lo) >> 28) & 7u;
        const bool irq = (static_cast<u32>(lo) >> 31) & 1u;
        const u32 addr = static_cast<u32>(lo >> 32) & ~0xFu;  // bit 31 = the tag's SPR bit
        bool end = false;
        c.qwc = qwc;
        switch (id) {
        case kTagRefe:
            c.madr = addr;
            c.tadr += 16u;
            end = true;
            break;
        case kTagCnt:
            c.madr = c.tadr + 16u;
            c.tadr = c.madr + qwc * 16u;
            break;
        case kTagNext:
            c.madr = c.tadr + 16u;
            c.tadr = addr;
            break;
        case kTagRef:
        case kTagRefs:
            c.madr = addr;
            c.tadr += 16u;
            break;
        case kTagCall:
            c.madr = c.tadr + 16u;
            if (asp >= 2) {
                log_once(n, 2, "CALL with ASP = 2 (address stack overflow); transfer ended");
                end = true;
                break;
            }
            c.asr[asp++] = c.madr + qwc * 16u;
            c.tadr = addr;
            break;
        case kTagRet:
            c.madr = c.tadr + 16u;
            if (asp > 0) c.tadr = c.asr[--asp];
            else end = true;
            break;
        default:  // kTagEnd
            c.madr = c.tadr + 16u;
            end = true;
            break;
        }
        moved += source_data(ctx, n, c);
        if (end || (tie && irq)) break;
    }
    c.chcr = (c.chcr & ~0x30u) | (asp << 4);
    return moved;
}

/// SPR_FROM normal mode: QWC qwords scratchpad SADR -> MADR.
u64 from_spr(Ctx* ctx, Chan& c) {
    const u64 q = c.qwc;
    for (u64 i = 0; i < q; ++i) {
        u64 lo, hi;
        read_qword(ctx, 0x80000000u | c.sadr, &lo, &hi);
        write_qword(ctx, c.madr, lo, hi);
        c.sadr = (c.sadr + 16u) & (kSprSize - 1);
        c.madr += 16u;
    }
    c.qwc = 0;
    return q;
}

bool is_source(int n, u32 chcr) {
    switch (n) {
    case kChVif0: case kChGif: case kChIpuTo: case kChSprTo: return true;
    case kChVif1: return (chcr & kChcrDir) != 0;
    default: return false;  // IPU_FROM, SPR_FROM
    }
}

/// STR written: runs the transfer and schedules its completion.
void start(Ctx* ctx, int n) {
    Chan& c = D().ch[n];
    const u32 mode = (c.chcr >> 2) & 3u;
    u64 moved = 0;
    if (n == kChGif) gs::set_time(ctx->cycles);  // the GS starts drawing what this walk delivers
    if (is_source(n, c.chcr)) {
        if (mode == 0) {
            moved = source_data(ctx, n, c);
        } else if (mode == 1) {
            moved = source_chain(ctx, n, c);
        } else {
            log_once(n, 3, "interleave / reserved mode not modelled; STR stays set");
            return;
        }
    } else if (n == kChSprFrom && mode == 0) {
        moved = from_spr(ctx, c);
    } else {
        log_once(n, 4, "destination transfer (chain / interleave / device -> memory) not modelled; STR stays set");
        return;
    }
    c.busy = true;
    c.done_at = ctx->cycles + transfer_cycles(moved);
    // The GIF FIFO is back-pressured by a busy GS: the transfer (and the FINISH/SIGNAL it carries)
    // completes only once the drawing it delivered is done (M3.5c).
    if (n == kChGif && gs::busy_until() > c.done_at) c.done_at = gs::busy_until();
    if (c.done_at < ctx->next_event) ctx->next_event = c.done_at;
}

void complete(int n) {
    Chan& c = D().ch[n];
    c.busy = false;
    c.chcr &= ~kChcrStr;
    D().cis |= 1u << n;
    const u32 ev = c.gs_events;
    c.gs_events = 0;
    if (ev) gs::raise_events(ev);
}

u32 sif_dstat(Ctx* ctx) { return static_cast<u32>(sif::mmio_read(ctx, kDStat, 4)); }

}  // namespace

void sync(u64 now) {
    for (;;) {
        int best = -1;
        for (int n = 0; n < kChannels; ++n) {
            const Chan& c = D().ch[n];
            if (c.busy && c.done_at <= now && (best < 0 || c.done_at < D().ch[best].done_at)) best = n;
        }
        if (best < 0) return;
        complete(best);
    }
}

u64 next_event() {
    u64 t = clock::kNever;
    for (const Chan& c : D().ch)
        if (c.busy && c.done_at < t) t = c.done_at;
    return t;
}

u64 chan_read(Ctx* ctx, u32 phys, u32 width) {
    u32 off = 0;
    const int n = channel_of(phys, &off);
    if (n < 0) return 0;
    sync(ctx->cycles);
    const Chan& c = D().ch[n];
    u32 v = 0;
    switch (off & ~0xFu) {
    case 0x00: v = c.chcr; break;
    case 0x10: v = c.madr; break;
    case 0x20: v = c.qwc; break;
    case 0x30: v = c.tadr; break;
    case 0x40: v = c.asr[0]; break;
    case 0x50: v = c.asr[1]; break;
    case 0x80: v = c.sadr; break;
    default: return 0;
    }
    if ((off & 0xFu) >= 4) return 0;
    return narrow(v, off & 3u, width);
}

void chan_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    u32 off = 0;
    const int n = channel_of(phys, &off);
    if (n < 0 || (off & 0xFu) >= 4) return;
    sync(ctx->cycles);
    Chan& c = D().ch[n];
    const u32 byte = off & 3u;
    switch (off & ~0xFu) {
    case 0x00: {
        const u32 v = merge32(c.chcr, byte, width, value);
        const bool was = (c.chcr & kChcrStr) != 0;
        if (was) {
            if (!(v & kChcrStr)) {  // stop: the transfer is abandoned, nothing completes
                c.busy = false;
                c.gs_events = 0;
                c.chcr = v;
            }
            return;  // writes while running are otherwise ignored
        }
        c.chcr = v;
        if (v & kChcrStr) start(ctx, n);
        return;
    }
    case 0x10: c.madr = merge32(c.madr, byte, width, value); return;
    case 0x20: c.qwc = merge32(c.qwc, byte, width, value) & 0xFFFFu; return;
    case 0x30: c.tadr = merge32(c.tadr, byte, width, value); return;
    case 0x40: c.asr[0] = merge32(c.asr[0], byte, width, value); return;
    case 0x50: c.asr[1] = merge32(c.asr[1], byte, width, value); return;
    case 0x80: c.sadr = merge32(c.sadr, byte, width, value) & 0x3FF0u; return;
    default: return;
    }
}

u64 ctrl_read(Ctx* ctx, u32 phys, u32 width) {
    if ((phys & ~7u) == kDStat) return narrow(stat(ctx), phys & 7u, width);
    return sif::mmio_read(ctx, phys, width);
}

void ctrl_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    if ((phys & ~7u) == kDStat && (phys & 7u) == 0) {
        sync(ctx->cycles);
        D().cis &= ~(static_cast<u32>(value) & kCisMask);
    }
    sif::mmio_write(ctx, phys, width, value);  // SIF CIS (write 1 to clear), CIM (toggle), storage
}

u64 enable_read(Ctx*, u32 phys, u32 width) {
    const u32 reg = phys & ~0xFu;
    if (reg != kDEnableR && reg != kDEnableW) return 0;
    return narrow(D().enablew, phys & 3u, width);
}

void enable_write(Ctx*, u32 phys, u32 width, u64 value) {
    if ((phys & ~0xFu) != kDEnableW || (phys & 0xFu) >= 4) return;
    D().enablew = merge32(D().enablew, phys & 3u, width, value);
}

u32 stat(Ctx* ctx) {
    sync(ctx->cycles);
    return sif_dstat(ctx) | (D().cis & ~kSifChannels);
}

u32 pending(Ctx* ctx) {
    const u32 s = stat(ctx);
    return s & (s >> 16) & kCisMask;
}

void ack(Ctx*, int channel) {
    if (channel < 0 || channel >= kChannels) return;
    D().cis &= ~(1u << channel);
    sif::dmac_ack(channel);
}

bool set_mask(int channel, bool enabled) { return sif::dmac_set_mask(channel, enabled); }

bool cpcond0(Ctx* ctx, u32 pending) {
    const recomp::rt::MmioClock at(ctx, pending);
    const u32 cpc = static_cast<u32>(sif::mmio_read(ctx, kDPcr, 4)) & kCisMask;
    return ((~cpc | stat(ctx)) & kCisMask) == kCisMask;
}

void reset_channels() {
    Dmac& d = D();
    for (int n = 0; n < kChannels; ++n) {
        if (kBase[n]) d.ch[n] = Chan{};
    }
    d.cis = 0;
}

u32 chcr(int n) { return D().ch[n].chcr; }
u32 madr(int n) { return D().ch[n].madr; }
u32 qwc(int n) { return D().ch[n].qwc; }
u32 tadr(int n) { return D().ch[n].tadr; }
bool busy(int n) { return D().ch[n].busy; }

void reset() { D() = Dmac{}; }

}  // namespace ps2::dmac
