// VIF1 registers as storage (ps2/vif.h).
#include "ps2/vif.h"

namespace ps2::vif {

namespace {

constexpr u32 kVif1Base = 0x10003C00u;
constexpr u32 kFbrst = 0x10003C10u;
constexpr u32 kRegs = 64;  // 0x10003C00..0x10003FF0

u32 g_vif1[kRegs] = {};

}  // namespace

u64 vif1_read(Ctx*, u32 phys, u32 width) {
    const u32 idx = ((phys - kVif1Base) >> 4) & (kRegs - 1);
    if ((phys & 0xFu) >= 4) return 0;
    u64 v = g_vif1[idx] >> (8 * (phys & 3u));
    return width >= 4 ? v : v & ((1ull << (8 * width)) - 1);
}

void vif1_write(Ctx*, u32 phys, u32 width, u64 value) {
    if ((phys & 0xFu) >= 4) return;
    const u32 idx = ((phys - kVif1Base) >> 4) & (kRegs - 1);
    if ((phys & ~0xFu) == kFbrst) {
        if (value & 1u) reset_vif1();  // RST; FBRST itself stays 0
        return;
    }
    const u32 byte = phys & 3u;
    const u64 mask = (width >= 4 ? 0xFFFFFFFFull : ((1ull << (8 * width)) - 1)) << (8 * byte);
    g_vif1[idx] = static_cast<u32>((g_vif1[idx] & ~mask) | ((value << (8 * byte)) & mask));
}

void reset_vif1() {
    for (u32& r : g_vif1) r = 0;
}

}  // namespace ps2::vif
