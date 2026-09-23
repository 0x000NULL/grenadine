// HLE cdvdfsv S-command server 0x80000593 (M3.3). A booted IOP runs CDVDMAN/CDVDFSV, so the
// server is registered from the start (rpc_servers.cpp).
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk ee/rpc/cdvd/src/scmd.c
// (the EE client: function numbers CD_SCMD_*, sceCdReadClock sends nothing, receives 16 bytes
// and reads `int result` at +0 and the 8-byte sceCdCLOCK at +4; ps2time/convertfrombcd treat the
// clock as BCD and as JST), common/include/libcdvd-common.h (sceCdCLOCK: stat, second, minute,
// hour, pad, day, month, year) and iop/cdvd/cdvdfsv (the server writes m_retres then the clock).
//
// Determinism (DECISIONS #26): there is no wall clock. The RTC always reads the fixed time of
// the host: device's timestamps (DECISIONS #22), 2000-01-01 00:00:00, stat 0 (clock running,
// battery fine). The PS2 RTC keeps Japan time (ps2time() converts from JST), so the guest's
// time() starts from 1999-12-31 15:00:00 UTC every run.
#include "iop_internal.h"

namespace ps2::iop {

namespace {

constexpr u32 kScmdReadClock = 1;

constexpr u8 bcd(u32 v) { return static_cast<u8>(((v / 10) << 4) | (v % 10)); }

}  // namespace

u32 cdvd_scmd_call(Ctx*, u32 fno, u32 buf, u32) {
    for (u32 i = 0; i < 32; i += 4) ram_write32(buf + i, 0);  // the largest S-command reply is 18 bytes
    switch (fno) {
    case kScmdReadClock: {
        // {int result; sceCdCLOCK clock} with result 1 = success.
        const u8 clock[8] = {
            0,        // stat
            bcd(0),   // second
            bcd(0),   // minute
            bcd(0),   // hour
            0,        // pad
            bcd(1),   // day
            bcd(1),   // month
            bcd(0),   // year - 2000
        };
        ram_write32(buf, 1);
        for (u32 i = 0; i < 8; ++i) ram_write8(buf + 4 + i, clock[i]);
        return buf;
    }
    default:
        // Every S-command returns its result in the first word; 0 is each one's failure / "no
        // disc" answer (e.g. sceCdGetDiskType -> SCECdNODISC), which is also the truth here.
        log_once("cdvdfsv S-command (not modelled)", fno, "answers result 0");
        return buf;
    }
}

}  // namespace ps2::iop
