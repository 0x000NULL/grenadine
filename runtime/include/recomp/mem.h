// Guest memory access helpers. Used by the interpreter, by emitted code and by main_stub when
// it loads the image. Part of the runtime ABI (recomp/abi.h).
//
// Address decoding (guest virtual `addr`, 32-bit). ps2tek "EE memory map" plus the TLB mapping
// ps2sdk's crt0 installs with _InitTLB; there is no TLB model, these fixed rules stand in for it:
//
//   segment (addr >> 28)  what it is                                  decoded as
//   0x0, 0x2              KUSEG RAM, cached / uncached (0x20000000)    RAM, addr & 0x1FFFFFFF
//   0x3                   uncached-accelerated RAM (UCAB, 0x30000000)  RAM, addr & 0x0FFFFFFF
//   0x1                   KUSEG I/O + BIOS (identity)                  MMIO / BIOS window
//   0x7                   scratchpad 0x70000000..0x70003FFF            spr; the rest unmapped
//   0x8, 0xA              KSEG0 / KSEG1 mirrors of RAM                 RAM, addr & 0x1FFFFFFF
//   0x9, 0xB              KSEG0 / KSEG1 mirrors of I/O + BIOS          MMIO / BIOS window
//   0x5, 0xD, 0xF         nothing (bit 28 set, neither I/O nor UCAB)   unmapped
//   0x4, 0x6, 0xC, 0xE    nothing under ps2sdk's TLB; still folded onto RAM like the M0 helpers
//                         (rejecting them would cost the RAM fast path a compare)
//
//   1. RAM fast path first: phys = addr & 0x1FFFFFFF; phys + size <= 32 MB -> ram. One mask and
//      one compare for every cached/uncached/KSEG RAM access. Unaligned accesses are allowed
//      (memcpy); the R5900 traps on misaligned lw/ld etc. but that is not modelled.
//   2. Off the fast path the top four address bits decide, BEFORE anything treats the masked
//      address as I/O: the UCAB alias 0x3xxxxxxx is 0x1xxxxxxx after `& 0x1FFFFFFF`, which would
//      be the MMIO window. It is RAM (addr & 0x0FFFFFFF, all 32 MB, as Play! maps it);
//      0x32000000..0x3FFFFFFF is unmapped, never I/O. gsKit builds its render queues there.
//   3. Scratchpad window 0x70000000..0x70003FFF -> spr.
//   4. Segments 0x1/0x9/0xB with phys < 0x1FC00000 -> ps2::mmio_* dispatcher (platforms/ps2),
//      handed phys = addr & 0x1FFFFFFF. That includes the VU memories at 0x11000000..0x1100FFFF
//      (plain storage in Ctx, ps2/mmio.h), which stay off the RAM fast path: rare EE targets.
//   5. Everything else — [32 MB, 0x10000000) of the RAM segments, 0x32000000..0x3FFFFFFF, the
//      BIOS window 0x1FC00000..0x1FFFFFFF, segments 0x5/0xD/0xF and the rest of 0x7 — is
//      unmapped: reads return 0, writes are ignored, one stderr line per (address, direction).
// 128-bit accesses (lq/sq) mask the low 4 bits of the address first, as the hardware does. A
// 128-bit MMIO access is delivered as two 64-bit accesses (low half first).
// lwl/lwr/ldl/ldr are not here: they are interpreter/emitter concerns built on these helpers.
#pragma once
#include <cstring>

#include "common/types.h"
#include "ps2/mmio.h"
#include "recomp/ctx.h"

namespace recomp::rt {

inline constexpr u32 kPhysMask = 0x1FFFFFFFu;
inline constexpr u32 kSprBase = 0x70000000u;
inline constexpr u32 kMmioBase = 0x10000000u;
inline constexpr u32 kBiosBase = 0x1FC00000u;
inline constexpr u32 kUcabSegment = 0x3u;      // addr >> 28 of the UCAB alias
inline constexpr u32 kUcabMask = 0x0FFFFFFFu;  // UCAB address -> RAM offset
/// Segments (addr >> 28) that mirror the I/O + BIOS window: 0x1 (KUSEG), 0x9 (KSEG0), 0xB (KSEG1).
inline constexpr u32 kMmioSegments = (1u << 0x1) | (1u << 0x9) | (1u << 0xB);

/// Logs "recomp: unmapped read/write at 0x........" once per (address, direction).
void mem_log_unmapped(u32 addr, bool write);

/// Host pointer for an access of `size` bytes at `addr` if it lands wholly inside RAM (through
/// any RAM alias, UCAB included) or the scratchpad, nullptr otherwise (MMIO or unmapped; the
/// caller takes the slow path).
inline u8* mem_host_ptr(Ctx* ctx, u32 addr, u32 size) {
    const u32 phys = addr & kPhysMask;
    if (phys + size <= kRamSize) return ctx->ram + phys;  // fast path
    if ((addr >> 28) == kUcabSegment) {
        const u32 off = addr & kUcabMask;
        return off + size <= kRamSize ? ctx->ram + off : nullptr;
    }
    if ((addr & ~(kSprSize - 1)) == kSprBase) {
        const u32 off = addr & (kSprSize - 1);
        return off + size <= kSprSize ? ctx->spr + off : nullptr;
    }
    return nullptr;
}

/// True if `addr` (a guest virtual address) reaches the MMIO dispatcher: segment 0x1, 0x9 or 0xB
/// below the BIOS window. The dispatcher is handed `addr & kPhysMask`.
inline bool mem_is_mmio(u32 addr) {
    return ((kMmioSegments >> (addr >> 28)) & 1u) != 0 && (addr & kPhysMask) < kBiosBase;
}

/// The clock an MMIO access sees. Every device behind the dispatcher is a function of
/// ctx->cycles (timers, INTC, GS CSR, DMAC completions; ps2/clock.h). The interpreter adds each
/// instruction's cycles before executing it, so its accesses see the exact cycle. Translated
/// code adds its block's cycles only at the block's exits, so it passes `pending` = the block's
/// cycles up to and including the accessing instruction (as for ops::cop0_mfc0), and the access
/// runs with ctx->cycles advanced by that much, then restored (the block's exit adds it for
/// good). Both modes therefore read and write devices at the same cycle (DECISIONS #61). The
/// RAM / scratchpad fast path never looks at `pending`; the interpreter and host code pass 0.
///
/// `pending` has no default (review N3, DECISIONS #68): every helper takes it explicitly, and
/// the two-argument (read) / three-argument (write) forms at the end of this file, which pass 0,
/// exist only outside generated code. A generated TU defines RECOMP_GENERATED_TU before its first
/// include (src/emit/emit.cpp), so an emitter call site that forgets `pending` does not compile.
struct MmioClock {
    MmioClock(Ctx* c, u32 p) : ctx(c), pending(p) { ctx->cycles += pending; }
    ~MmioClock() { ctx->cycles -= pending; }
    MmioClock(const MmioClock&) = delete;
    MmioClock& operator=(const MmioClock&) = delete;
    Ctx* ctx;
    u32 pending;
};

// ---------------------------------------------------------------------------------- reads

inline u8 mem_read8(Ctx* ctx, u32 addr, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 1)) return *p;
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        return ps2::mmio_read8(ctx, phys);
    }
    mem_log_unmapped(addr, false);
    return 0;
}

inline u16 mem_read16(Ctx* ctx, u32 addr, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 2)) {
        u16 v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        return ps2::mmio_read16(ctx, phys);
    }
    mem_log_unmapped(addr, false);
    return 0;
}

inline u32 mem_read32(Ctx* ctx, u32 addr, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 4)) {
        u32 v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        return ps2::mmio_read32(ctx, phys);
    }
    mem_log_unmapped(addr, false);
    return 0;
}

inline u64 mem_read64(Ctx* ctx, u32 addr, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 8)) {
        u64 v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        return ps2::mmio_read64(ctx, phys);
    }
    mem_log_unmapped(addr, false);
    return 0;
}

/// lq: the low 4 address bits are ignored.
inline u128 mem_read128(Ctx* ctx, u32 addr, u32 pending) {
    addr &= ~0xFu;
    u128 v;
    if (u8* p = mem_host_ptr(ctx, addr, 16)) {
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        v.d[0] = ps2::mmio_read64(ctx, phys);
        v.d[1] = ps2::mmio_read64(ctx, phys + 8);
        return v;
    }
    mem_log_unmapped(addr, false);
    v.d[0] = v.d[1] = 0;
    return v;
}

// --------------------------------------------------------------------------------- writes

inline void mem_write8(Ctx* ctx, u32 addr, u8 value, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 1)) {
        *p = value;
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        ps2::mmio_write8(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

inline void mem_write16(Ctx* ctx, u32 addr, u16 value, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 2)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        ps2::mmio_write16(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

inline void mem_write32(Ctx* ctx, u32 addr, u32 value, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 4)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        ps2::mmio_write32(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

inline void mem_write64(Ctx* ctx, u32 addr, u64 value, u32 pending) {
    if (u8* p = mem_host_ptr(ctx, addr, 8)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        ps2::mmio_write64(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

/// sq: the low 4 address bits are ignored.
inline void mem_write128(Ctx* ctx, u32 addr, const u128& value, u32 pending) {
    addr &= ~0xFu;
    if (u8* p = mem_host_ptr(ctx, addr, 16)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(addr)) {
        const MmioClock at(ctx, pending);
        ps2::mmio_write64(ctx, phys, value.d[0]);
        ps2::mmio_write64(ctx, phys + 8, value.d[1]);
        return;
    }
    mem_log_unmapped(addr, true);
}

// ---------------------------------------------------------------- host / interpreter forms

#ifndef RECOMP_GENERATED_TU
/// The interpreter and host code (HLE servers, tests) access memory at ctx->cycles: pending 0.
/// Not declared in generated code (see MmioClock).
inline u8 mem_read8(Ctx* ctx, u32 addr) { return mem_read8(ctx, addr, 0u); }
inline u16 mem_read16(Ctx* ctx, u32 addr) { return mem_read16(ctx, addr, 0u); }
inline u32 mem_read32(Ctx* ctx, u32 addr) { return mem_read32(ctx, addr, 0u); }
inline u64 mem_read64(Ctx* ctx, u32 addr) { return mem_read64(ctx, addr, 0u); }
inline u128 mem_read128(Ctx* ctx, u32 addr) { return mem_read128(ctx, addr, 0u); }
inline void mem_write8(Ctx* ctx, u32 addr, u8 value) { mem_write8(ctx, addr, value, 0u); }
inline void mem_write16(Ctx* ctx, u32 addr, u16 value) { mem_write16(ctx, addr, value, 0u); }
inline void mem_write32(Ctx* ctx, u32 addr, u32 value) { mem_write32(ctx, addr, value, 0u); }
inline void mem_write64(Ctx* ctx, u32 addr, u64 value) { mem_write64(ctx, addr, value, 0u); }
inline void mem_write128(Ctx* ctx, u32 addr, const u128& value) { mem_write128(ctx, addr, value, 0u); }
#endif

}  // namespace recomp::rt
