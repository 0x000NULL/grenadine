// Runtime ABI version. Generated code embeds kAbiVersion (EmbeddedImage::abi_version); main_stub
// refuses to start a game whose image was generated against a different version.
//
// The ABI covers everything generated code and the runtime agree on by layout or signature:
//   - Ctx layout (recomp/ctx.h): offsets of gpr/hi/lo/pc are static_asserted there and emitted
//     code may address them directly.
//   - EntryFn signature and the Entry/EntryTable layout (recomp/dispatch.h), plus the name and
//     type of the generated symbol `g_recomp_entries`.
//   - EmbeddedSegment/EmbeddedImage layout (recomp/image.h) and the symbol `g_recomp_image`.
//   - The memory helpers (recomp/mem.h): address decoding rules, alignment masking of 128-bit
//     accesses, unmapped/MMIO routing.
// Bump kAbiVersion whenever any of these change.
//
// History: 1 = placeholder before the runtime existed; 2 = first real layout (Ctx, EntryTable,
// EmbeddedImage, mem helpers defined); 3 = VU0 macro-mode state appended to Ctx (vf, vacc, vi,
// vu0_mem; M1.7). Existing offsets unchanged, but sizeof(Ctx) and the new fields are ABI.
// 4 = Ctx::handover appended and the generated-code macros RECOMP_REQUEST_INTERP /
// RECOMP_BAD_ENTRY (recomp/gen_support.h, rt::gen_bad_entry) added (M1.13, DECISIONS #15);
// existing offsets unchanged.
// 5 = COP0 model (M1.6): Ctx::cop0_count renamed cop0_count_bias (Count ticks with cycles),
// cop0_regs/pccr/pcr0/pcr1/perf_sync appended, plus EE-visible VU memory vu0_micro, vu1_micro,
// vu1_mem (M1.15); generated code calls ps2::ops::cop0_mfc0/cop0_mtc0. Offsets before `handover`
// unchanged.
// 6 = virtual clock and interrupts (M2.2, DECISIONS #20): Ctx::next_event inserted after
// `handover` (offsets from cop0_regs on shift by 8), the generated-code poll RECOMP_POLL
// (recomp/gen_support.h) at back-edges, ps2::ops::cop0_ei for EI, Trace::cycles_idle appended.
// Offsets up to `handover` unchanged.
// 7 = memory decode (M3.3, DECISIONS #30): the UCAB alias 0x3xxxxxxx is RAM (addr & 0x0FFFFFFF),
// no longer the MMIO window; only segments 0x1/0x9/0xB reach MMIO (0x5/0xD/0xF and the non-spr
// part of 0x7 are unmapped). Ctx unchanged.
// 8 = MMIO at the instruction's cycle (M4.5, DECISIONS #61): the rt::mem_* helpers take a
// trailing `pending` cycle count (rt::MmioClock) and ps2::dmac::cpcond0 a second argument;
// generated code passes its block's cycles so far to both. Ctx unchanged.
#pragma once

namespace recomp::rt {
inline constexpr unsigned kAbiVersion = 8;
unsigned abi_version();
}  // namespace recomp::rt
