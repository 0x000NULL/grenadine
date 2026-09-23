// GS privileged registers (ps2/gs.h).
#include "ps2/gs.h"

#include "ps2/clock.h"

namespace ps2::gs {

namespace {

constexpr u32 kBase = 0x12000000u;
constexpr u32 kCsr = 0x12001000u;
constexpr u32 kImr = 0x12001010u;

struct Gs {
    u64 regs[2][16] = {};   // [0] = 0x120000x0, [1] = 0x120010x0 (CSR/IMR slots unused)
    u32 events = 0;         // SIGNAL / FINISH / EDWINT
    u64 hsint_ack_line = 0; // HSINT set once hlines(now) > this
    u64 vsint_ack_field = 0;
    u64 imr = 0;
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

void csr_set_event(u32 bits) { G().events |= bits & (kCsrSignal | kCsrFinish | kCsrEdwint); }

u64 imr() { return G().imr; }
void set_imr(u64 value) { G().imr = value; }

u64 mmio_read(Ctx* ctx, u32 phys, u32 width) {
    const u32 byte = phys & 7u;
    const u32 reg = phys & ~7u;
    if (reg == kCsr) return narrow(csr_read(ctx->cycles), byte, width);
    if (reg == kImr) return narrow(G().imr, byte, width);
    if (u64* p = slot(phys)) return (phys & 8u) ? 0 : narrow(*p, byte, width);
    return 0;
}

void mmio_write(Ctx* ctx, u32 phys, u32 width, u64 value) {
    Gs& g = G();
    const u32 byte = phys & 7u;
    const u32 reg = phys & ~7u;
    if (reg == kCsr) {
        if (byte != 0) return;
        const u32 v = static_cast<u32>(value);
        if (v & kCsrReset) g.events = 0;
        g.events &= ~(v & (kCsrSignal | kCsrFinish | kCsrEdwint));
        if (v & kCsrHsint) g.hsint_ack_line = clock::hlines(ctx->cycles);
        if (v & kCsrVsint) g.vsint_ack_field = clock::vblank_starts(ctx->cycles);
        return;
    }
    u64* p = reg == kImr ? &g.imr : slot(phys);
    if (!p || (phys & 8u)) return;
    const u64 mask = (width >= 8 ? ~0ull : ((1ull << (8 * width)) - 1)) << (8 * byte);
    *p = (*p & ~mask) | ((value << (8 * byte)) & mask);
}

void reset() { G() = Gs{}; }

}  // namespace ps2::gs
