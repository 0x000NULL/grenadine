// Guest memory access helpers. Used by the interpreter, by emitted code and by main_stub when
// it loads the image. Part of the runtime ABI (recomp/abi.h).
//
// Address decoding (guest virtual `addr`, 32-bit):
//   1. Scratchpad window 0x70000000..0x70003FFF -> spr. Checked BEFORE masking: the 0x7xxxxxxx
//      address never goes through `& 0x1FFFFFFF`.
//   2. phys = addr & 0x1FFFFFFF. This folds the KUSEG/KSEG0/KSEG1 aliases (0x0..., 0x2...,
//      0x8..., 0xA...) onto one physical map.
//   3. phys < 32 MB -> ram fast path. Unaligned accesses are allowed (memcpy); the R5900 traps
//      on misaligned lw/ld etc. but that is not modelled at M0.
//   4. 0x10000000 <= phys < 0x1FC00000 -> ps2::mmio_* dispatcher (platforms/ps2). That includes
//      the VU memories at 0x11000000..0x1100FFFF (plain storage in Ctx, ps2/mmio.h), which stay
//      off the RAM fast path: they are rare EE targets and the fast path keeps one compare.
//   5. Everything else — [32 MB, 0x10000000) and the BIOS window 0x1FC00000..0x1FFFFFFF — is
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

/// Logs "recomp: unmapped read/write at 0x........" once per (address, direction).
void mem_log_unmapped(u32 addr, bool write);

/// Host pointer for an access of `size` bytes at `addr` if it lands wholly inside RAM or the
/// scratchpad, nullptr otherwise (MMIO or unmapped; the caller takes the slow path).
inline u8* mem_host_ptr(Ctx* ctx, u32 addr, u32 size) {
    if ((addr & ~(kSprSize - 1)) == kSprBase) {
        const u32 off = addr & (kSprSize - 1);
        return off + size <= kSprSize ? ctx->spr + off : nullptr;
    }
    const u32 phys = addr & kPhysMask;
    return phys + size <= kRamSize ? ctx->ram + phys : nullptr;
}

inline bool mem_is_mmio(u32 phys) { return phys >= kMmioBase && phys < kBiosBase; }

// ---------------------------------------------------------------------------------- reads

inline u8 mem_read8(Ctx* ctx, u32 addr) {
    if (u8* p = mem_host_ptr(ctx, addr, 1)) return *p;
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) return ps2::mmio_read8(ctx, phys);
    mem_log_unmapped(addr, false);
    return 0;
}

inline u16 mem_read16(Ctx* ctx, u32 addr) {
    if (u8* p = mem_host_ptr(ctx, addr, 2)) {
        u16 v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) return ps2::mmio_read16(ctx, phys);
    mem_log_unmapped(addr, false);
    return 0;
}

inline u32 mem_read32(Ctx* ctx, u32 addr) {
    if (u8* p = mem_host_ptr(ctx, addr, 4)) {
        u32 v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) return ps2::mmio_read32(ctx, phys);
    mem_log_unmapped(addr, false);
    return 0;
}

inline u64 mem_read64(Ctx* ctx, u32 addr) {
    if (u8* p = mem_host_ptr(ctx, addr, 8)) {
        u64 v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) return ps2::mmio_read64(ctx, phys);
    mem_log_unmapped(addr, false);
    return 0;
}

/// lq: the low 4 address bits are ignored.
inline u128 mem_read128(Ctx* ctx, u32 addr) {
    addr &= ~0xFu;
    u128 v;
    if (u8* p = mem_host_ptr(ctx, addr, 16)) {
        std::memcpy(&v, p, sizeof v);
        return v;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) {
        v.d[0] = ps2::mmio_read64(ctx, phys);
        v.d[1] = ps2::mmio_read64(ctx, phys + 8);
        return v;
    }
    mem_log_unmapped(addr, false);
    v.d[0] = v.d[1] = 0;
    return v;
}

// --------------------------------------------------------------------------------- writes

inline void mem_write8(Ctx* ctx, u32 addr, u8 value) {
    if (u8* p = mem_host_ptr(ctx, addr, 1)) {
        *p = value;
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) {
        ps2::mmio_write8(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

inline void mem_write16(Ctx* ctx, u32 addr, u16 value) {
    if (u8* p = mem_host_ptr(ctx, addr, 2)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) {
        ps2::mmio_write16(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

inline void mem_write32(Ctx* ctx, u32 addr, u32 value) {
    if (u8* p = mem_host_ptr(ctx, addr, 4)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) {
        ps2::mmio_write32(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

inline void mem_write64(Ctx* ctx, u32 addr, u64 value) {
    if (u8* p = mem_host_ptr(ctx, addr, 8)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) {
        ps2::mmio_write64(ctx, phys, value);
        return;
    }
    mem_log_unmapped(addr, true);
}

/// sq: the low 4 address bits are ignored.
inline void mem_write128(Ctx* ctx, u32 addr, const u128& value) {
    addr &= ~0xFu;
    if (u8* p = mem_host_ptr(ctx, addr, 16)) {
        std::memcpy(p, &value, sizeof value);
        return;
    }
    const u32 phys = addr & kPhysMask;
    if (mem_is_mmio(phys)) {
        ps2::mmio_write64(ctx, phys, value.d[0]);
        ps2::mmio_write64(ctx, phys + 8, value.d[1]);
        return;
    }
    mem_log_unmapped(addr, true);
}

}  // namespace recomp::rt
