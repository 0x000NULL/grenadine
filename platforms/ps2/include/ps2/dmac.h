// EE DMAC: channel registers, transfers and completion interrupts (M2.3, DECISIONS #23).
//
// Registers (ps2tek "DMAC"): channel n at its base + 0x00 CHCR, 0x10 MADR, 0x20 QWC, 0x30 TADR,
// 0x40 ASR0, 0x50 ASR1, 0x80 SADR.
//   0 VIF0 0x10008000   1 VIF1 0x10009000   2 GIF 0x1000A000   3 IPU_FROM 0x1000B000
//   4 IPU_TO 0x1000B400 8 SPR_FROM 0x1000D000   9 SPR_TO 0x1000D400
// Channels 5/6/7 (SIF0/1/2) and the D_CTRL/D_PCR/D_SQWC/D_RBOR/D_RBSR/D_STADR storage stay in
// the SIF module (ps2/sif.h). This module fronts the control block 0x1000E000..0x1000E0FF: it
// forwards every access there to sif::mmio_read/mmio_write and merges in the channel-status
// (CIS) bits of its own channels on D_STAT. D_STAT's mask bits (CIM) live only in the SIF module,
// so there is one mask and SIF0's own CIS keeps working unchanged.
//   CHCR  0 DIR, 2-3 MOD (0 normal, 1 chain, 2 interleave), 4-5 ASP, 6 TTE, 7 TIE, 8 STR,
//         16-31 TAG (bits 16-31 of the last DMAtag read).
//   MADR/TADR/ASR0/ASR1  bits 0-30 address (low 4 bits ignored), bit 31 = scratchpad.
//   SADR  bits 0-13 scratchpad address (low 4 bits ignored), SPR_FROM/SPR_TO only.
//   D_STAT 0-9 CIS (write 1 to clear), 16-25 CIM (write 1 to reverse).
//   D_PCR  0-9 CPC: CPCOND0 = ((~CPC | CIS) & 0x3FF) == 0x3FF (BC0F/BC0T test it).
// D_ENABLEW (0x1000F590) and D_ENABLER (0x1000F520, reads D_ENABLEW) are storage; the
// suspend bit is not modelled.
//
// Addressing: bit 31 selects the scratchpad (offset & 0x3FF0, so a transfer wraps inside the
// 16 KB); otherwise bits 0-28 are a physical address (bits 29-30 are not decoded, as PCSX2's
// dmaGetAddr: 0x2xxxxxxx reaches RAM, a UCAB 0x3xxxxxxx address does not - gsKit subtracts
// 0x30000000 itself) and anything below 0x10000000 is main RAM modulo 32 MB (the retail decode;
// every qword is masked on its own, so a transfer that runs off the end wraps). Other addresses
// (e.g. VU memory) read zeros and drop writes, logged once.
//
// Transfers (source = memory -> device):
//   * normal mode: QWC qwords from MADR; MADR advances, QWC ends 0.
//   * source chain: DMAtags at TADR (REFE/CNT/NEXT/REF/REFS/CALL/RET/END, ps2tek); CALL pushes
//     the return address into ASR0/ASR1 (ASP 0..2; a third CALL is an error: the transfer
//     ends, logged); RET pops, or ends the chain after its data when ASP is 0; TTE hands the tag
//     qword to the device before the data (the GIF skips it, as Play! does; SPR_TO stores it);
//     IRQ with CHCR.TIE ends the transfer after that tag's data. Starting in chain mode with
//     QWC > 0 first transfers QWC qwords from MADR and treats CHCR.TAG as the last tag read
//     (ps2tek). A chain longer than kMaxChainTags tags is cut there (logged): nothing
//     observable on hardware, only a guard against a looping list.
//   * devices: GIF (ch2) -> the PATH3 GIFtag parser (ps2/gif.h); SPR_TO (ch9) -> scratchpad at
//     SADR; VIF0/VIF1/IPU_TO payloads are walked and discarded (logged once; VIF is M5).
//   * destination: SPR_FROM (ch8) normal mode copies scratchpad SADR -> MADR. Destination chain,
//     interleave, VIF1 with DIR = 0 and IPU_FROM are not modelled: logged once, STR stays set.
// D_CTRL.DMAE and the D_PCR priority/enable bits are not consulted (the BIOS sets DMAE at boot;
// there is no BIOS here). Channels do not share bus time: each one completes on its own clock.
//
// Timing: the data moves when STR is written (the whole walk runs at once, reading memory as it
// is at that moment). The observable completion (CHCR.STR clear, D_STAT CIS bit n, the DMAC
// interrupt through the kernel's delivery path, CPCOND0, and the GS SIGNAL/FINISH events the
// GIF saw) happens at
//     done = start_cycle + kSetupCycles + kCyclesPerQword * Q
// EE cycles, Q = data qwords + DMAtags read (a TTE tag counts once). That is one qword per BUSCLK
// (the 128-bit bus at 147.456 MHz = 2 EE cycles) plus a fixed 8-BUSCLK setup. Completion is an
// event of the M2.2 queue: next_event() feeds Ctx::next_event and events_next_wake(); sync(now)
// performs every completion due at or before `now` in (cycle, channel) order. Register reads
// of the channels, D_STAT, CPCOND0 and GS CSR sync first, so a guest that polls sees the
// completion at exactly `done` (in translated code: at the block-start cycle, DECISIONS #20).
#pragma once
#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::dmac {

using recomp::rt::Ctx;

inline constexpr int kChannels = 10;
inline constexpr int kChVif0 = 0;
inline constexpr int kChVif1 = 1;
inline constexpr int kChGif = 2;
inline constexpr int kChIpuFrom = 3;
inline constexpr int kChIpuTo = 4;
inline constexpr int kChSprFrom = 8;
inline constexpr int kChSprTo = 9;

inline constexpr u32 kChcrDir = 1u << 0;
inline constexpr u32 kChcrTte = 1u << 6;
inline constexpr u32 kChcrTie = 1u << 7;
inline constexpr u32 kChcrStr = 1u << 8;

inline constexpr u32 kTagRefe = 0, kTagCnt = 1, kTagNext = 2, kTagRef = 3, kTagRefs = 4, kTagCall = 5,
                     kTagRet = 6, kTagEnd = 7;

inline constexpr u64 kSetupCycles = 16;    // 8 BUSCLK
inline constexpr u64 kCyclesPerQword = 2;  // 1 BUSCLK
inline constexpr u32 kMaxChainTags = 1u << 20;

/// f(Q): EE cycles from STR to completion for Q qwords (data + tags).
constexpr u64 transfer_cycles(u64 qwords) { return kSetupCycles + kCyclesPerQword * qwords; }

/// Channel blocks 0x10008000..0x1000B7FF and 0x1000D000..0x1000D7FF. `width` in bytes.
u64 chan_read(Ctx* ctx, u32 phys, u32 width);
void chan_write(Ctx* ctx, u32 phys, u32 width, u64 value);
/// Control block 0x1000E000..0x1000E0FF (forwarded to ps2/sif.h, D_STAT merged).
u64 ctrl_read(Ctx* ctx, u32 phys, u32 width);
void ctrl_write(Ctx* ctx, u32 phys, u32 width, u64 value);
/// D_ENABLER / D_ENABLEW block 0x1000F500..0x1000F5FF.
u64 enable_read(Ctx* ctx, u32 phys, u32 width);
void enable_write(Ctx* ctx, u32 phys, u32 width, u64 value);

/// Performs every completion due at or before cycle `now`.
void sync(u64 now);
/// Earliest pending completion cycle (clock::kNever if no transfer is in flight).
u64 next_event();

/// D_STAT as the guest reads it (after sync to ctx->cycles).
u32 stat(Ctx* ctx);
/// DMAC interrupt lines for the kernel: CIS & CIM per channel (after sync to ctx->cycles).
u32 pending(Ctx* ctx);
/// Clears CIS bit `channel` (the kernel acknowledges before running handlers).
void ack(Ctx* ctx, int channel);
/// Sets or clears CIM bit `channel` (_EnableDmac / _DisableDmac). Returns the old state.
bool set_mask(int channel, bool enabled);
/// CPCOND0 (BC0F/BC0T), after sync to ctx->cycles + `pending` (translated code passes its
/// block's cycles up to and including the branch, like the memory helpers: rt::MmioClock,
/// DECISIONS #61; the interpreter passes 0). No default: an emitter call site cannot omit it
/// (review N3, DECISIONS #68).
bool cpcond0(Ctx* ctx, u32 pending);

/// ResetEE(INIT_DMAC): stops channels 0-4/8/9 without completing them and zeroes their
/// registers and CIS bits. The SIF channels keep their state (the HLE IOP link stays up).
void reset_channels();

/// Channel `n`'s registers (tests).
u32 chcr(int n);
u32 madr(int n);
u32 qwc(int n);
u32 tadr(int n);
bool busy(int n);

/// Forgets everything (kernel_reset()).
void reset();

}  // namespace ps2::dmac
