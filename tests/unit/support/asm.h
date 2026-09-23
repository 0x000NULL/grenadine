// Tiny constexpr R5900 instruction packer for hand-assembled test programs. Same field layout
// r5900_vectors.inc documents:
//   31..26 op | 25..21 rs | 20..16 rt | 15..11 rd | 10..6 sa | 5..0 funct | 15..0 imm | 25..0 target
// Opcode / function numbers come from lift/r5900/ee_decode.h (ps2::ee::opc). Fields are masked
// to their width so a negative immediate packs as its 16-bit two's complement.
#pragma once
#include "common/types.h"

namespace recomp::test {

constexpr u32 mk_rtype(u32 op, u32 rs, u32 rt, u32 rd, u32 sa, u32 fn) {
    return ((op & 0x3Fu) << 26) | ((rs & 0x1Fu) << 21) | ((rt & 0x1Fu) << 16) |
           ((rd & 0x1Fu) << 11) | ((sa & 0x1Fu) << 6) | (fn & 0x3Fu);
}

constexpr u32 mk_itype(u32 op, u32 rs, u32 rt, s32 imm) {
    return ((op & 0x3Fu) << 26) | ((rs & 0x1Fu) << 21) | ((rt & 0x1Fu) << 16) |
           (static_cast<u32>(imm) & 0xFFFFu);
}

constexpr u32 mk_jtype(u32 op, u32 target) {
    return ((op & 0x3Fu) << 26) | (target & 0x3FFFFFFu);
}

}  // namespace recomp::test
