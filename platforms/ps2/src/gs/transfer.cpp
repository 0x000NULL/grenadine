// GS transfers (ps2/gs/transfer.h).
#include "ps2/gs/transfer.h"

#include <cstdio>

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"

namespace ps2::gs::transfer {

namespace {

constexpr u32 kDirHostToLocal = 0, kDirLocalToHost = 1, kDirLocalToLocal = 2, kDirOff = 3;

struct Params {
    u32 sbp = 0, sbw = 0, spsm = 0, dbp = 0, dbw = 0, dpsm = 0;
    u32 ssax = 0, ssay = 0, dsax = 0, dsay = 0, order = 0, rrw = 0, rrh = 0;
};

struct State {
    u32 dir = kDirOff;  // running transfer (kDirOff = none)
    Params p;
    u32 i = 0, j = 0;   // next pixel of the rectangle (column, row)
    u64 acc = 0;        // bit accumulator of the pixel stream
    u32 nbits = 0;
    bool readback = false;  // local->host stream not fully read yet
    u64 pixels = 0;
    bool logged_idle_hwreg = false, logged_abandon = false, logged_bpp = false;
};

State& S() {
    static State s;
    return s;
}

Params latch() {
    const u64 blt = gp_read(kRegBitbltbuf), pos = gp_read(kRegTrxpos), reg = gp_read(kRegTrxreg);
    Params p;
    p.sbp = static_cast<u32>(blt) & 0x3FFFu;
    p.sbw = static_cast<u32>(blt >> 16) & 0x3Fu;
    p.spsm = static_cast<u32>(blt >> 24) & 0x3Fu;
    p.dbp = static_cast<u32>(blt >> 32) & 0x3FFFu;
    p.dbw = static_cast<u32>(blt >> 48) & 0x3Fu;
    p.dpsm = static_cast<u32>(blt >> 56) & 0x3Fu;
    p.ssax = static_cast<u32>(pos) & 0x7FFu;
    p.ssay = static_cast<u32>(pos >> 16) & 0x7FFu;
    p.dsax = static_cast<u32>(pos >> 32) & 0x7FFu;
    p.dsay = static_cast<u32>(pos >> 48) & 0x7FFu;
    p.order = static_cast<u32>(pos >> 59) & 3u;
    p.rrw = static_cast<u32>(reg) & 0xFFFu;
    p.rrh = static_cast<u32>(reg >> 32) & 0xFFFu;
    return p;
}

u32 mask_bits(u32 bits) { return bits >= 32 ? 0xFFFFFFFFu : (1u << bits) - 1u; }

/// Advances the rectangle cursor; ends the transfer after the last pixel.
void step(State& s) {
    if (++s.i == s.p.rrw) {
        s.i = 0;
        if (++s.j == s.p.rrh) s.dir = kDirOff;
    }
}

void local_to_local(State& s) {
    const Params& p = s.p;
    if (psm_transfer_bits(p.spsm) != psm_transfer_bits(p.dpsm) && !s.logged_bpp) {
        s.logged_bpp = true;
        std::fprintf(stderr, "gs: local->local transfer between PSM 0x%02x and 0x%02x (different bits per pixel); copied as read\n",
                     p.spsm, p.dpsm);
    }
    const bool bottom_up = p.order == 1 || p.order == 3;
    const bool right_to_left = p.order == 2 || p.order == 3;
    for (u32 jj = 0; jj < p.rrh; ++jj) {
        const u32 j = bottom_up ? p.rrh - 1 - jj : jj;
        for (u32 ii = 0; ii < p.rrw; ++ii) {
            const u32 i = right_to_left ? p.rrw - 1 - ii : ii;
            const u32 v = read_pixel(p.spsm, p.sbp, p.sbw, (p.ssax + i) & 2047u, (p.ssay + j) & 2047u);
            write_pixel(p.dpsm, p.dbp, p.dbw, (p.dsax + i) & 2047u, (p.dsay + j) & 2047u, v);
            ++s.pixels;
        }
    }
}

}  // namespace

void start(u64 trxdir) {
    State& s = S();
    if (s.dir != kDirOff && !s.logged_abandon) {
        s.logged_abandon = true;
        std::fprintf(stderr, "gs: TRXDIR written while a transfer was still running; the old one is abandoned\n");
    }
    s.dir = kDirOff;
    s.p = latch();
    s.i = s.j = 0;
    s.acc = 0;
    s.nbits = 0;
    s.readback = false;
    const u32 dir = static_cast<u32>(trxdir) & 3u;
    if (dir == kDirOff || s.p.rrw == 0 || s.p.rrh == 0) return;
    if (dir == kDirLocalToLocal) {
        local_to_local(s);
        return;
    }
    s.dir = dir;
    s.readback = dir == kDirLocalToHost;
}

void hwreg(u64 data) {
    State& s = S();
    if (s.dir != kDirHostToLocal) {
        if (!s.logged_idle_hwreg) {
            s.logged_idle_hwreg = true;
            std::fprintf(stderr, "gs: HWREG data without a running host->local transfer (dropped)\n");
        }
        return;
    }
    const Params& p = s.p;
    const u32 bits = psm_transfer_bits(p.dpsm);
    const u64 mask = mask_bits(bits);
    for (u32 b = 0; b < 8 && s.dir == kDirHostToLocal; ++b) {
        s.acc |= ((data >> (8 * b)) & 0xFFu) << s.nbits;
        s.nbits += 8;
        while (s.nbits >= bits && s.dir == kDirHostToLocal) {
            const u32 v = static_cast<u32>(s.acc & mask);
            s.acc >>= bits;
            s.nbits -= bits;
            write_pixel(p.dpsm, p.dbp, p.dbw, (p.dsax + s.i) & 2047u, (p.dsay + s.j) & 2047u, v);
            ++s.pixels;
            step(s);
        }
    }
    if (s.dir != kDirHostToLocal) {
        // Finished inside this doubleword: whatever is left of it is padding.
        s.acc = 0;
        s.nbits = 0;
    }
}

bool readback_pending() {
    const State& s = S();
    return s.dir == kDirLocalToHost || (s.readback && s.nbits > 0);
}

u64 read64() {
    State& s = S();
    if (!readback_pending()) return 0;
    const Params& p = s.p;
    const u32 bits = psm_transfer_bits(p.spsm);
    u64 out = 0;
    u32 filled = 0;
    while (filled < 64) {
        if (s.nbits >= 8) {
            out |= (s.acc & 0xFFu) << filled;
            s.acc >>= 8;
            s.nbits -= 8;
            filled += 8;
            continue;
        }
        if (s.dir != kDirLocalToHost) {
            // All pixels read: a last half byte (4-bit data), then zero padding.
            if (s.nbits) out |= (s.acc & 0xFFu) << filled;
            s.acc = 0;
            s.nbits = 0;
            break;
        }
        const u32 v = read_pixel(p.spsm, p.sbp, p.sbw, (p.ssax + s.i) & 2047u, (p.ssay + s.j) & 2047u);
        s.acc |= static_cast<u64>(v & mask_bits(bits)) << s.nbits;
        s.nbits += bits;
        step(s);
    }
    if (s.dir != kDirLocalToHost && s.nbits == 0) s.readback = false;
    return out;
}

bool host_to_local_active() { return S().dir == kDirHostToLocal; }
u64 pixels_written() { return S().pixels; }

void serialize(u32 (&out)[kStateWords]) {
    const State& s = S();
    const Params& p = s.p;
    const u32 v[kStateWords] = {s.dir, p.sbp, p.sbw, p.spsm, p.dbp, p.dbw, p.dpsm, p.ssax, p.ssay, p.dsax,
                                p.dsay, p.order, p.rrw, p.rrh, s.i, s.j, static_cast<u32>(s.acc),
                                static_cast<u32>(s.acc >> 32), s.nbits, s.readback ? 1u : 0u};
    for (u32 k = 0; k < kStateWords; ++k) out[k] = v[k];
}

void reset() { S() = State{}; }

}  // namespace ps2::gs::transfer
