// VIF1 registers as storage (M2.3; VIF processing is M5).
//
// 0x10003C00..0x10003FFF (ps2tek "VIF"): VIF1_STAT, FBRST, ERR, MARK, CYCLE, MODE, NUM, MASK,
// CODE, ITOPS, BASE, OFST, TOPS, ITOP, TOP, R0-R3, C0-C3, one 32-bit register per 16 bytes.
// Every register is plain storage, except that a write to FBRST (0x10003C10) with bit 0 (RST)
// set zeroes all of them and FBRST itself reads 0. VIF1_STAT therefore reads as written (0 after
// reset: idle, FIFO empty), which is what init_scr / libgraph expect of an idle VIF1.
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::vif {

using recomp::rt::Ctx;

u64 vif1_read(Ctx* ctx, u32 phys, u32 width);
void vif1_write(Ctx* ctx, u32 phys, u32 width, u64 value);

/// ResetEE(INIT_VIF1), kernel_reset().
void reset_vif1();

}  // namespace ps2::vif
