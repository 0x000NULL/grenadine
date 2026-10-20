// SIF (EE <-> IOP sub-system interface) and the HLE IOP behind it (DECISIONS.md #12).
//
// EE side (what the guest sees):
//   * SIF registers at 0x1000F200.. (ps2tek "SIF"): MSCOM 0x1000F200, SMCOM 0x1000F210,
//     MSFLG 0x1000F220, SMFLG 0x1000F230, CTRL 0x1000F240, BD6 0x1000F260; also reachable
//     through the SifGetReg/SifSetReg syscalls (sifdma.h numbering: 1 MAINADDR, 2 SUBADDR,
//     3 MSFLAG, 4 SMFLAG) together with the kernel's software registers 0x80000000.. (SUBADDR,
//     MAINADDR, RPCINIT, ...).
//   * DMAC registers of channels 5 (SIF0, IOP->EE, 0x1000C000), 6 (SIF1, EE->IOP, 0x1000C400)
//     and 7 (SIF2, 0x1000C800) plus D_CTRL/D_STAT/D_PCR/D_SQWC/D_RBSR/D_RBOR at 0x1000E000.
//     D_STAT channel bits are write-1-to-clear, its mask bits write-1-to-toggle (ps2tek).
//   * The SifSetDma syscall (the EE->IOP SIF1 transfer list) and SifSetDChain (arms SIF0).
//
// IOP side (HLE, platforms/ps2/src/iop/): 2 MB of IOP RAM, the IOP half of ps2sdk's sifcmd and
// sifrpc protocols (system commands CHANGE_SADDR / SET_SREG / INIT_CMD / RESET_CMD and the RPC
// commands BIND / CALL / RDATA answered with RPC_END), and RPC servers implemented in C++:
//   0x80000001 fileio (ioman-compatible "FILEIO" server; fd 1/2 writes go to the console sink),
//   0x80000003 iopheap (bump allocator in IOP RAM; loads fail with -ENOENT: no ROM, no host fs),
//   0x80000006 loadfile (SifLoadModule resolves rom0:/host:/... names against an HLE module
//              table; loading an HLE module registers its servers; anything else is KE_NOFILE),
//   0x80000593 cdvdfsv S-commands (sceCdReadClock answers a fixed clock, 2000-01-01 00:00:00),
//   0x8000010F/0x8000011F padman (rom0:PADMAN protocol) and 0x80000100/0x80000101 (XPADMAN /
//              ps2sdk padman.irx protocol), registered by loadfile; one DualShock 2 on port 0,
//              state STABLE, buttons from ps2/iop/pad.h (none pressed by default),
//   0x0870884E audsrv (ps2sdk's open audsrv IRX, registered by loadfile; ps2/iop/audio.h): the PCM
//              ring drained once per 512-frame period of the virtual clock; audsrv_wait_audio
//              blocks (its end packet waits for the period that frees the space), and the
//              fill-buffer callback is an IOP -> EE RPC to the EE's own server 0x0870884E.
//   0x80000400 mcserv (rom0:MCSERV old protocol, rom0:XMCSERV / ps2sdk mcserv.irx both; registered
//              by loadfile; ps2/iop/memcard.h): the memory cards are host folders <mc-dir>/mc0, mc1.
// IOP->EE packets queue until SIF0 is armed (SifSetDChain), are then "DMAed" into EE memory
// (extra data first, then the packet into the EE command buffer) and raise DMAC channel 5.
// Every unknown command id, server id or function number is logged once (the backlog).
#pragma once
#include <cstddef>

#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::sif {

using recomp::rt::Ctx;

// ---------------------------------------------------------------- protocol constants
inline constexpr u32 kCmdSystem = 0x80000000u;
inline constexpr u32 kCmdChangeSaddr = kCmdSystem | 0;
inline constexpr u32 kCmdSetSreg = kCmdSystem | 1;
inline constexpr u32 kCmdInitCmd = kCmdSystem | 2;
inline constexpr u32 kCmdResetCmd = kCmdSystem | 3;
inline constexpr u32 kCmdRpcEnd = kCmdSystem | 8;
inline constexpr u32 kCmdRpcBind = kCmdSystem | 9;
inline constexpr u32 kCmdRpcCall = kCmdSystem | 10;
inline constexpr u32 kCmdRpcRdata = kCmdSystem | 12;

inline constexpr u32 kRegMainAddr = 1;  // MSCOM
inline constexpr u32 kRegSubAddr = 2;   // SMCOM
inline constexpr u32 kRegMsFlag = 3;
inline constexpr u32 kRegSmFlag = 4;
inline constexpr u32 kSysRegSubAddr = 0x80000000u;
inline constexpr u32 kSysRegMainAddr = 0x80000001u;
inline constexpr u32 kSysRegRpcInit = 0x80000002u;

inline constexpr u32 kStatSifInit = 0x10000u;
inline constexpr u32 kStatCmdInit = 0x20000u;
inline constexpr u32 kStatBootEnd = 0x40000u;

inline constexpr u32 kDmaIntI = 0x02u;
inline constexpr u32 kDmaIntO = 0x04u;
inline constexpr u32 kDmaErt = 0x40u;

inline constexpr u32 kServerFileio = 0x80000001u;
inline constexpr u32 kServerIopHeap = 0x80000003u;
inline constexpr u32 kServerLoadfile = 0x80000006u;
inline constexpr u32 kServerCdvdScmd = 0x80000593u;
inline constexpr u32 kServerPadOld1 = 0x8000010Fu;  // rom0:PADMAN
inline constexpr u32 kServerPadOld2 = 0x8000011Fu;
inline constexpr u32 kServerPadNew1 = 0x80000100u;  // rom0:XPADMAN, ps2sdk padman.irx
inline constexpr u32 kServerPadNew2 = 0x80000101u;
inline constexpr u32 kServerAudsrv = 0x0870884Eu;  // ps2sdk audsrv.irx; also the EE callback server
inline constexpr u32 kServerMcserv = 0x80000400u;  // rom0:MCSERV / XMCSERV, ps2sdk mcserv.irx (libmc)

inline constexpr u32 kIopRamSize = 2u << 20;
/// IOP address of the IOP sifcmd receive buffer (published in SMCOM).
inline constexpr u32 kIopCmdBuffer = 0x0001E000u;

// ------------------------------------------------------------------- packet helpers
/// sifcmd-common.h SifCmdHeader_t: word 0 = psize (bits 0..7) | dsize (bits 8..31), word 1 =
/// dest, word 2 = cid, word 3 = opt. A packet is at most 128 bytes (8 quadwords).
struct CmdHeader {
    u32 psize = 0;
    u32 dsize = 0;
    u32 dest = 0;
    u32 cid = 0;
    u32 opt = 0;
};
inline constexpr std::size_t kCmdPacketMax = 128;

CmdHeader header_read(const u8* packet);
void header_write(u8* packet, const CmdHeader& h);
/// Little-endian word `index` of a packet (word 0 is the first header word).
u32 packet_word(const u8* packet, u32 index);
void packet_set_word(u8* packet, u32 index, u32 value);

// ------------------------------------------------------------------------- EE side
/// SifGetReg / SifSetReg (hardware registers 1..4 and the kernel's 0x80000000.. registers).
u32 get_reg(u32 reg);
void set_reg(u32 reg, u32 value);
/// SifSetDma: `count` SifDmaTransfer_t {src, dest, size, attr} at guest `list`. Copies each
/// EE block into IOP RAM and runs the IOP command handler for a transfer flagged
/// SIF_DMA_INT_O. Returns a non-zero transfer id (0 = failure, e.g. count <= 0).
u32 set_dma(Ctx* ctx, u32 list, s32 count);
/// SifSetDChain: arms SIF0 (channel 5) and delivers the next queued IOP->EE packet if any.
void set_dchain(Ctx* ctx);

/// DMAC / SIF register block (the ranges listed above). `width` in bytes.
u64 mmio_read(Ctx* ctx, u32 phys, u32 width);
void mmio_write(Ctx* ctx, u32 phys, u32 width, u64 value);
/// True for the physical addresses mmio_read/mmio_write own.
bool mmio_owns(u32 phys);

/// DMAC interrupt lines as the EE kernel sees them: D_STAT channel-status bits that are also
/// unmasked (CIS & CIM), one bit per channel.
u32 dmac_pending();
/// Clears D_STAT channel-status bit `channel` (the kernel acknowledges before running handlers).
void dmac_ack(int channel);
/// Sets or clears D_STAT mask bit `channel` (_EnableDmac / _DisableDmac). Returns the old state.
bool dmac_set_mask(int channel, bool enabled);

// ------------------------------------------------------------------------ IOP side
/// IOP RAM (kIopRamSize bytes). Addresses are masked to 21 bits like the IOP's own mirrors.
u8* iop_ram();
/// Number of IOP->EE packets waiting for SIF0 to be armed.
std::size_t pending_packets();
/// Brings the HLE IOP's own periodic work up to ctx->cycles: once per VBLANK start, padman DMAs
/// the state of every open pad into its EE pad area; once per audio period (ps2/iop/audio.h),
/// audsrv drains its ring and answers a blocked wait / sends its callback. Called by
/// events_service and events_idle_advance (every VBLANK start is a scheduled event, ps2/timer.h;
/// the audio periods are iop_next_event()).
void iop_sync(Ctx* ctx);
/// Cycle of the next audio period while audsrv runs, else clock::kNever (ps2/events.h adds it to
/// Ctx::next_event).
u64 iop_next_event();
/// The same, but only when that period can wake an idle guest (a blocked audsrv_wait_audio or an
/// armed fill-buffer callback); kNever otherwise, so a guest that sleeps forever still ends as a
/// deadlock instead of idling from period to period. Skipped periods are caught up by iop_sync.
u64 iop_next_wake();
/// Forgets everything (registers, IOP RAM, queues, servers' state, logged-once sets).
void reset();

}  // namespace ps2::sif
