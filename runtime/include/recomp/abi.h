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
#pragma once

namespace recomp::rt {
inline constexpr unsigned kAbiVersion = 4;
unsigned abi_version();
}  // namespace recomp::rt
