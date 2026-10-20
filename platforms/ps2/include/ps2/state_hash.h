// The guest state that `--deterministic` hashes (M2.5, DECISIONS.md #26). This header is the one
// place that says which state is hashed and in which byte order; the runtime
// (recomp/state_hash.h) only runs a hash over the bytes this serializer produces.
//
// Byte stream, in this order, every multi-byte value little-endian (the guest's own order), so
// the bytes are the same on every host:
//   1. "CTX1" then the architectural Ctx fields (runtime/include/recomp/ctx.h):
//        gpr[0..31] (each d[0], d[1]), hi (d[0], d[1]), lo (d[0], d[1]), pc, sa, cop0_status,
//        cop0_cause, cop0_epc, cop0_count_bias, fpr[0..31], fcr31, acc, cycles (u64),
//        vf[0..31] (d[0], d[1]), vacc (d[0], d[1]), vi[0..31], cop0_regs[0..31], cop0_pccr,
//        cop0_pcr0, cop0_pcr1, cop0_perf_sync (u64), exit_code (s32 as u32), exited (u32 0/1).
//      Left out: ram/spr/trace (host pointers; RAM and scratchpad contents are items 2 and 3),
//      pending_irq (reserved, always 0), handover and next_event (dispatch bookkeeping whose
//      values depend on how often the two modes look at the clock, not guest state), and the VU
//      memories (item 5).
//   2. "RAM1" then EE main RAM, 32 MB, as stored (guest byte order).
//   3. "SPR1" then the scratchpad, 16 KB.
//   4. "GS01" then the GS: privileged bank 0 (0x12000000 + 16*i, i = 0..15; PMODE..BGCOLOR),
//      bank 1 (0x12001000 + 16*i, i = 0..15; slot 0 is CSR as read at ctx->cycles, slot 1 IMR,
//      slot 8 SIGLBLID), each u64; then general registers 0x00..0x7F (u64 each, gs::gp_read);
//      then the internal PACKED Q (u32).
//   5. "VU01" then VU0 micro (4 KB), VU0 data (4 KB), VU1 micro (16 KB), VU1 data (16 KB).
//   6. "GSM1" then the GS local memory, 4 MB as stored (32-bit words little-endian; M3.4,
//      ps2/gs/local_memory.h), then the transfer state, gs::transfer::kStateWords (20) u32:
//      running direction (3 = none), the latched SBP, SBW, SPSM, DBP, DBW, DPSM, SSAX, SSAY,
//      DSAX, DSAY, DIR, RRW, RRH, the rectangle cursor i, j, the stream bit accumulator (low
//      word, high word), its bit count, and the local->host "not fully read" flag
//      (ps2/gs/transfer.h). Rasterizer state joins this item at M3.5.
//   7. "PAD1" then the SHA-256 (32 bytes) of the installed pad script's bytes, or 32 zero bytes
//      without one (M4.1, ps2/iop/pad.h input_digest, DECISIONS #54): the script is an input of
//      the run, so two runs with different scripts never share a hash by accident, even before
//      the guest reads the pad.
//   8. "AUD1" then the audio output so far (M4.2, ps2/iop/audio.h state_bytes, DECISIONS #57):
//      periods emitted (u64), underruns (u64), SHA-256 (32 bytes) of every emitted frame (the
//      `--audio-wav` data bytes), so a run's sound and its underrun count are part of every record.
//   9. "MC01" then the memory cards (M4.3, ps2/iop/memcard.h state_bytes, DECISIONS #58): per port
//      0 and 1 a u32 state (0 not touched by the guest yet, 1 empty port, 2 unformatted, 3
//      formatted) and the SHA-256 of the card tree (every entry's path, kind, mode, attr, times,
//      size and bytes; 32 zero bytes unless formatted), as it is at the record. A card the guest
//      never touched hashes as zeros, so its folder's content cannot change a run that ignores it.
// The 4-byte tags keep a component from sliding into its neighbour.
//
// Reading the state has no side effects (CSR is computed with gs::csr_read, which does not sync
// the DMAC), so hashing never changes what the guest does next.
#pragma once
#include <cstddef>

#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2 {

/// Receives the serialized state in pieces (any sizes). `user` is the caller's pointer.
using StateFeed = void (*)(void* user, const u8* data, std::size_t len);

/// Feeds items 1-9 above, in order, to `feed`.
void state_serialize(const recomp::rt::Ctx* ctx, StateFeed feed, void* user);

/// Item 1 alone (the architectural Ctx fields), for tests and the field list's own checks.
void state_serialize_ctx(const recomp::rt::Ctx* ctx, StateFeed feed, void* user);

}  // namespace ps2
