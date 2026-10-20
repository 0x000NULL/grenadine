// SIF transport + the IOP half of ps2sdk's sifcmd/sifrpc, HLE (ps2/sif.h, DECISIONS.md #12).
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk ee/kernel/src/sifcmd.c
// and sifrpc.c (EE client: packet layouts, which command answers which), iop/system/sifcmd
// (IOP side: INIT_CMD opt 0 publishes the EE receive buffer, opt != 0 is the RPC init that the
// IOP answers with SET_SREG(SIF_SREG_RPCINIT, 1); BIND/CALL/RDATA answered with RPC_END; a CALL
// with rmode 0 writes the end packet straight over the client's packet with no interrupt),
// common/include/sifcmd-common.h + sifrpc-common.h (field offsets), ps2tek (SIF registers, DMAC
// channel 5/6/7 and D_STAT).
#include "ps2/sif.h"

#include <cstdio>
#include <cstring>
#include <deque>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "iop_internal.h"
#include "ps2/kernel.h"
#include "recomp/mem.h"

namespace ps2 {
namespace iop {

namespace {
std::vector<u8>& ram_vec() {
    static std::vector<u8> ram(sif::kIopRamSize, 0);
    return ram;
}
std::set<std::pair<std::string, u32>>& logged() {
    static std::set<std::pair<std::string, u32>> s;
    return s;
}
}  // namespace

u8* ram_data() { return ram_vec().data(); }
void log_clear() { logged().clear(); }

u8 ram_read8(u32 addr) { return ram_vec()[addr & (sif::kIopRamSize - 1)]; }
void ram_write8(u32 addr, u8 value) { ram_vec()[addr & (sif::kIopRamSize - 1)] = value; }
u32 ram_read32(u32 addr) {
    u32 v = 0;
    for (u32 i = 0; i < 4; ++i) v |= static_cast<u32>(ram_read8(addr + i)) << (8 * i);
    return v;
}
void ram_write32(u32 addr, u32 value) {
    for (u32 i = 0; i < 4; ++i) ram_write8(addr + i, static_cast<u8>(value >> (8 * i)));
}

void log_once(const char* category, u32 key, const char* what) {
    if (!logged().insert({category, key}).second) return;
    std::fprintf(stderr, "iop: %s 0x%08x: %s\n", category, key, what);
}

}  // namespace iop

namespace sif {

namespace {

using recomp::rt::mem_read8;
using recomp::rt::mem_write8;

// ------------------------------------------------------------------- register state
constexpr u32 kDmacCh5 = 0x1000C000u;  // SIF0 IOP -> EE
constexpr u32 kDmacCh6 = 0x1000C400u;  // SIF1 EE -> IOP
constexpr u32 kDmacCh7 = 0x1000C800u;  // SIF2
constexpr u32 kDmacChSize = 0x100u;
constexpr u32 kDmacCtl = 0x1000E000u;  // D_CTRL .. D_STADR
constexpr u32 kDmacCtlSize = 0x100u;
constexpr u32 kDStat = 0x1000E010u;
constexpr u32 kSifRegs = 0x1000F200u;
constexpr u32 kSifRegsSize = 0x70u;
constexpr u32 kChcrStr = 0x100u;
constexpr int kSif0Channel = 5;

// Number of times an unknown server id may be bound before the HLE calls it a livelock
// (ps2sdk clients loop `while (bind() >= 0 && !cd.server)` forever).
constexpr u32 kBindRetryLimit = 10000;

struct QueuedPacket {
    std::vector<u8> packet;  // header included; psize/dsize/dest filled in
    u32 packet_dest = 0;     // EE address; 0 = the EE command buffer (eebuf)
    std::vector<u8> extra;   // copied to extra_dest before the packet
    u32 extra_dest = 0;
    bool irq = true;  // a command packet: consumes the SIF0 arming and raises channel 5
};

/// A CALL whose server answered kReplyDeferred: everything its end packet needs.
struct DeferredCall {
    u32 sid, rec_id, pkt_addr, rpc_id, cd, recvbuf, recv_size, rmode;
};

struct State {
    u32 chan[3][16] = {};  // ch5/6/7 registers, index = (offset >> 4) & 15 (CHCR, MADR, QWC, ...)
    u32 dctl[16] = {};     // 0x1000E000.. by (offset >> 4) & 15; D_STAT kept in dstat
    u32 dstat = 0;         // CIS bits 0..15, CIM bits 16..31
    u32 mscom = 0;
    u32 msflg = 0;
    u32 smflg = kStatSifInit | kStatCmdInit | kStatBootEnd;  // the HLE IOP is booted
    u32 ctrl = 0;
    u32 bd6 = 0;
    u32 sysregs[32] = {};  // kernel software registers 0x80000000..0x8000001F
    u32 dma_id = 0;
    // IOP sifcmd / sifrpc
    u32 eebuf = 0;          // EE address of the EE command receive buffer
    u32 iop_sregs[32] = {};
    std::deque<QueuedPacket> to_ee;
    std::vector<std::pair<u32, u32>> bind_misses;  // (sid, count)
    std::vector<DeferredCall> deferred;
};

State& S() {
    static State s;
    return s;
}

void log_unknown(const char* category, u32 key, const char* what) { iop::log_once(category, key, what); }

// -------------------------------------------------------------------- EE memory
void ee_write(Ctx* ctx, u32 addr, const u8* src, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) mem_write8(ctx, addr + static_cast<u32>(i), src[i]);
}

// ---------------------------------------------------------------- IOP -> EE (SIF0)
/// Delivers queued packets while SIF0 is armed. A command packet consumes the arming (the EE
/// handler re-arms with iSifSetDChain after copying it out) and raises DMAC channel 5.
void try_deliver(Ctx* ctx) {
    State& s = S();
    while (!s.to_ee.empty()) {
        QueuedPacket& q = s.to_ee.front();
        const bool armed = (s.chan[0][0] & kChcrStr) != 0;
        if (!armed) return;
        const u32 dest = q.packet_dest ? q.packet_dest : s.eebuf;
        if (dest == 0) {
            log_unknown("sif0", 0, "IOP->EE packet queued before the EE published its command buffer");
            return;
        }
        if (!q.extra.empty()) ee_write(ctx, q.extra_dest, q.extra.data(), q.extra.size());
        ee_write(ctx, dest, q.packet.data(), q.packet.size());
        const bool irq = q.irq;
        s.to_ee.pop_front();
        if (irq) {
            s.chan[0][0] &= ~kChcrStr;
            s.dstat |= 1u << kSif0Channel;
            return;
        }
    }
}

/// isceSifSendCmd on the IOP: queue `packet` (psize = its size) with optional extra data read
/// from IOP RAM at `extra_src`.
void send_to_ee(Ctx* ctx, u32 cid, std::vector<u8> packet, u32 extra_src, u32 extra_dest, u32 extra_size,
                u32 packet_dest = 0, bool irq = true) {
    QueuedPacket q;
    CmdHeader h = header_read(packet.data());
    h.psize = static_cast<u32>(packet.size());
    h.dsize = extra_size;
    h.dest = extra_size ? extra_dest : 0;
    h.cid = cid;
    header_write(packet.data(), h);
    if (extra_size) {
        q.extra.resize(extra_size);
        for (u32 i = 0; i < extra_size; ++i) q.extra[i] = iop::ram_read8(extra_src + i);
        q.extra_dest = extra_dest;
    }
    q.packet = std::move(packet);
    q.packet_dest = packet_dest;
    q.irq = irq;
    S().to_ee.push_back(std::move(q));
    try_deliver(ctx);
}

std::vector<u8> make_packet(std::size_t size) { return std::vector<u8>(size, 0); }

// ------------------------------------------------------------ IOP command handlers
/// SifRpcRendPkt_t (64 bytes): 4 rec_id, 5 pkt_addr, 6 rpc_id, 7 cd, 8 cid, 9 sd, 10 buf,
/// 11 cbuf (word indices, header = words 0..3).
std::vector<u8> make_rend(u32 rec_id, u32 pkt_addr, u32 rpc_id, u32 cd, u32 cid, u32 sd, u32 buf, u32 cbuf) {
    std::vector<u8> p = make_packet(64);
    packet_set_word(p.data(), 4, rec_id);
    packet_set_word(p.data(), 5, pkt_addr);
    packet_set_word(p.data(), 6, rpc_id);
    packet_set_word(p.data(), 7, cd);
    packet_set_word(p.data(), 8, cid);
    packet_set_word(p.data(), 9, sd);
    packet_set_word(p.data(), 10, buf);
    packet_set_word(p.data(), 11, cbuf);
    return p;
}

void rpc_bind(Ctx* ctx, const u8* pkt) {
    const u32 rec_id = packet_word(pkt, 4), pkt_addr = packet_word(pkt, 5), rpc_id = packet_word(pkt, 6);
    const u32 cd = packet_word(pkt, 7), sid = packet_word(pkt, 8);
    u32 sd = 0, buf = 0;
    if (const iop::Server* srv = iop::find_server(sid)) {
        sd = srv->sd;
        buf = srv->buf;
    } else {
        if (const char* name = iop::server_name(sid))
            log_unknown("RPC server of a module that is not loaded", sid,
                        (std::string(name) + ": bind answered with sd = NULL").c_str());
        else
            log_unknown("unknown RPC server id", sid, "bind answered with sd = NULL");
        State& s = S();
        u32* count = nullptr;
        for (auto& [k, n] : s.bind_misses)
            if (k == sid) count = &n;
        if (!count) {
            s.bind_misses.push_back({sid, 0});
            count = &s.bind_misses.back().second;
        }
        if (++*count >= kBindRetryLimit) {
            std::fprintf(stderr,
                         "iop: RPC server 0x%08x bound %u times without existing: the guest retries forever "
                         "(livelock), stopping\n",
                         sid, *count);
            ctx->exit_code = kExitRpcLivelock;
            ctx->exited = true;
        }
    }
    send_to_ee(ctx, kCmdRpcEnd, make_rend(rec_id, pkt_addr, rpc_id, cd, kCmdRpcBind, sd, buf, 0), 0, 0, 0);
}

void send_call_end(Ctx* ctx, u32 rec_id, u32 pkt_addr, u32 rpc_id, u32 cd, u32 recvbuf, u32 recv_size, u32 rmode,
                   u32 reply);

void rpc_call(Ctx* ctx, const u8* pkt) {
    const u32 rec_id = packet_word(pkt, 4), pkt_addr = packet_word(pkt, 5), rpc_id = packet_word(pkt, 6);
    const u32 cd = packet_word(pkt, 7), fno = packet_word(pkt, 8), send_size = packet_word(pkt, 9);
    const u32 recvbuf = packet_word(pkt, 10), recv_size = packet_word(pkt, 11), rmode = packet_word(pkt, 12);
    const u32 sd = packet_word(pkt, 13);
    u32 reply = 0;
    if (const iop::Server* srv = iop::find_server_by_sd(sd)) {
        reply = srv->call(ctx, fno, srv->buf, send_size);
        if (reply == iop::kReplyDeferred) {
            // The server thread blocks (audsrv_wait_audio): the end packet waits for
            // iop::rpc_complete. The EE client serializes its calls, so one per server suffices.
            State& s = S();
            DeferredCall d{srv->sid, rec_id, pkt_addr, rpc_id, cd, recvbuf, recv_size, rmode};
            bool replaced = false;
            for (DeferredCall& o : s.deferred)
                if (o.sid == srv->sid) {
                    log_unknown("second blocking RPC call to one server", srv->sid, "the first one is dropped");
                    o = d;
                    replaced = true;
                }
            if (!replaced) s.deferred.push_back(d);
            return;
        }
    } else {
        log_unknown("RPC call to unknown server data address", sd, "answered with no data");
    }
    send_call_end(ctx, rec_id, pkt_addr, rpc_id, cd, recvbuf, recv_size, rmode, reply);
}

void send_call_end(Ctx* ctx, u32 rec_id, u32 pkt_addr, u32 rpc_id, u32 cd, u32 recvbuf, u32 recv_size, u32 rmode,
                   u32 reply) {
    const u32 extra = reply ? recv_size : 0;
    if (rmode) {
        send_to_ee(ctx, kCmdRpcEnd, make_rend(rec_id, pkt_addr, rpc_id, cd, kCmdRpcCall, 0, 0, 0), reply, recvbuf,
                   extra);
    } else {
        // No end function and no waiter: the IOP writes the end packet straight over the
        // client's packet (rpc_id = rec_id = 0 frees it) and raises no EE interrupt.
        send_to_ee(ctx, kCmdRpcEnd, make_rend(0, pkt_addr, 0, cd, kCmdRpcCall, 0, 0, 0), reply, recvbuf, extra,
                   pkt_addr, false);
    }
}

void rpc_rdata(Ctx* ctx, const u8* pkt) {
    const u32 rec_id = packet_word(pkt, 4), pkt_addr = packet_word(pkt, 5), rpc_id = packet_word(pkt, 6);
    const u32 rd = packet_word(pkt, 7), src = packet_word(pkt, 8), dest = packet_word(pkt, 9);
    const u32 size = packet_word(pkt, 10);
    send_to_ee(ctx, kCmdRpcEnd, make_rend(rec_id, pkt_addr, rpc_id, rd, kCmdRpcRdata, src, dest, size), src, dest,
               size);
}

/// The IOP sifcmd interrupt handler: one packet sits in the IOP receive buffer.
void iop_handle_command(Ctx* ctx) {
    State& s = S();
    u8 pkt[kCmdPacketMax];
    for (u32 i = 0; i < kCmdPacketMax; ++i) pkt[i] = iop::ram_read8(kIopCmdBuffer + i);
    const CmdHeader h = header_read(pkt);
    switch (h.cid) {
    case kCmdChangeSaddr:
        s.eebuf = packet_word(pkt, 4);
        break;
    case kCmdSetSreg: {
        const u32 index = packet_word(pkt, 4);
        if (index < 32) s.iop_sregs[index] = packet_word(pkt, 5);
        break;
    }
    case kCmdInitCmd:
        if (h.opt == 0) {
            // sifcmd init: the EE publishes its receive buffer. CMDINIT is already set.
            s.eebuf = packet_word(pkt, 4);
            try_deliver(ctx);
        } else {
            // sifrpc init: the IOP answers with SET_SREG(SIF_SREG_RPCINIT = 0, 1).
            std::vector<u8> p = make_packet(24);
            packet_set_word(p.data(), 4, 0);
            packet_set_word(p.data(), 5, 1);
            send_to_ee(ctx, kCmdSetSreg, std::move(p), 0, 0, 0);
        }
        break;
    case kCmdResetCmd:
        log_unknown("SIF command", h.cid, "RESET_CMD (IOP reboot) ignored: the HLE IOP never reboots");
        break;
    case kCmdRpcBind:
        rpc_bind(ctx, pkt);
        break;
    case kCmdRpcCall:
        rpc_call(ctx, pkt);
        break;
    case kCmdRpcRdata:
        rpc_rdata(ctx, pkt);
        break;
    case kCmdRpcEnd:
        // The EE answers an RPC the IOP made to an EE server (audsrv's callbacks).
        iop::ee_rpc_end(ctx, pkt);
        break;
    default:
        log_unknown("unknown SIF command", h.cid, "ignored");
        break;
    }
}

}  // namespace

// ------------------------------------------------------------- HLE server helpers
}  // namespace sif

namespace iop {

bool rpc_complete(Ctx* ctx, u32 sid, u32 reply) {
    sif::State& s = sif::S();
    for (std::size_t i = 0; i < s.deferred.size(); ++i) {
        if (s.deferred[i].sid != sid) continue;
        const sif::DeferredCall d = s.deferred[i];
        s.deferred.erase(s.deferred.begin() + static_cast<std::ptrdiff_t>(i));
        sif::send_call_end(ctx, d.rec_id, d.pkt_addr, d.rpc_id, d.cd, d.recvbuf, d.recv_size, d.rmode, reply);
        return true;
    }
    return false;
}

void send_cmd_to_ee(Ctx* ctx, u32 cid, const u8* packet, u32 size) {
    sif::send_to_ee(ctx, cid, std::vector<u8>(packet, packet + size), 0, 0, 0);
}

}  // namespace iop

namespace sif {

// ------------------------------------------------------------------ packet helpers
u32 packet_word(const u8* packet, u32 index) {
    u32 v;
    std::memcpy(&v, packet + index * 4, 4);
    return v;
}

void packet_set_word(u8* packet, u32 index, u32 value) { std::memcpy(packet + index * 4, &value, 4); }

CmdHeader header_read(const u8* packet) {
    CmdHeader h;
    const u32 w0 = packet_word(packet, 0);
    h.psize = w0 & 0xFFu;
    h.dsize = w0 >> 8;
    h.dest = packet_word(packet, 1);
    h.cid = packet_word(packet, 2);
    h.opt = packet_word(packet, 3);
    return h;
}

void header_write(u8* packet, const CmdHeader& h) {
    packet_set_word(packet, 0, (h.psize & 0xFFu) | (h.dsize << 8));
    packet_set_word(packet, 1, h.dest);
    packet_set_word(packet, 2, h.cid);
    packet_set_word(packet, 3, h.opt);
}

// ------------------------------------------------------------------------- EE side
u32 get_reg(u32 reg) {
    State& s = S();
    switch (reg) {
    case kRegMainAddr:
        return s.mscom;
    case kRegSubAddr:
        return kIopCmdBuffer;
    case kRegMsFlag:
        return s.msflg;
    case kRegSmFlag:
        return s.smflg;
    default:
        if ((reg & 0x80000000u) && (reg & 0x7FFFFFFFu) < 32) return s.sysregs[reg & 31];
        log_unknown("SifGetReg register", reg, "reads 0");
        return 0;
    }
}

void set_reg(u32 reg, u32 value) {
    State& s = S();
    switch (reg) {
    case kRegMainAddr:
        s.mscom = value;
        return;
    case kRegSubAddr:
        return;  // SMCOM belongs to the IOP
    case kRegMsFlag:
        s.msflg |= value;  // EE writes set MSFLG bits (ps2tek)
        return;
    case kRegSmFlag:
        s.smflg &= ~value;  // EE writes clear SMFLG bits (ps2tek)
        return;
    default:
        if ((reg & 0x80000000u) && (reg & 0x7FFFFFFFu) < 32) {
            s.sysregs[reg & 31] = value;
            return;
        }
        log_unknown("SifSetReg register", reg, "write ignored");
        return;
    }
}

u32 set_dma(Ctx* ctx, u32 list, s32 count) {
    if (count <= 0 || count > 32) return 0;
    bool command = false;
    for (s32 i = 0; i < count; ++i) {
        const u32 t = list + static_cast<u32>(i) * 16u;
        const u32 src = recomp::rt::mem_read32(ctx, t);
        const u32 dest = recomp::rt::mem_read32(ctx, t + 4);
        const u32 size = (recomp::rt::mem_read32(ctx, t + 8) + 15u) & ~15u;  // whole quadwords
        const u32 attr = recomp::rt::mem_read32(ctx, t + 12);
        for (u32 b = 0; b < size; ++b) iop::ram_write8(dest + b, mem_read8(ctx, src + b));
        if (attr & kDmaIntO) {
            if ((dest & (kIopRamSize - 1)) == kIopCmdBuffer)
                command = true;
            else
                log_unknown("SIF1 transfer with IOP interrupt to a non-command address", dest, "no handler");
        }
    }
    State& s = S();
    if (++s.dma_id == 0) s.dma_id = 1;
    const u32 id = s.dma_id;
    if (command) iop_handle_command(ctx);
    return id;
}

void set_dchain(Ctx* ctx) {
    S().chan[0][0] |= kChcrStr;
    try_deliver(ctx);
}

// ---------------------------------------------------------------------------- MMIO
bool mmio_owns(u32 phys) {
    return (phys - kDmacCh5) < kDmacChSize || (phys - kDmacCh6) < kDmacChSize || (phys - kDmacCh7) < kDmacChSize ||
           (phys - kDmacCtl) < kDmacCtlSize || (phys - kSifRegs) < kSifRegsSize;
}

u64 mmio_read(Ctx*, u32 phys, u32) {
    State& s = S();
    if (phys == kDStat) return s.dstat;
    for (int c = 0; c < 3; ++c) {
        const u32 base = kDmacCh5 + static_cast<u32>(c) * 0x400u;
        if (phys - base < kDmacChSize) return s.chan[c][((phys - base) >> 4) & 15];
    }
    if (phys - kDmacCtl < kDmacCtlSize) return s.dctl[((phys - kDmacCtl) >> 4) & 15];
    switch (phys) {
    case 0x1000F200u:
        return s.mscom;
    case 0x1000F210u:
        return kIopCmdBuffer;
    case 0x1000F220u:
        return s.msflg;
    case 0x1000F230u:
        return s.smflg;
    case 0x1000F240u:
        return s.ctrl;
    case 0x1000F260u:
        return s.bd6;
    default:
        return 0;
    }
}

void mmio_write(Ctx* ctx, u32 phys, u32, u64 value64) {
    State& s = S();
    const u32 value = static_cast<u32>(value64);
    if (phys == kDStat) {
        s.dstat &= ~(value & 0xFFFFu);                    // CIS: write 1 to clear
        s.dstat ^= value & 0xFFFF0000u;                    // CIM: write 1 to toggle
        return;
    }
    for (int c = 0; c < 3; ++c) {
        const u32 base = kDmacCh5 + static_cast<u32>(c) * 0x400u;
        if (phys - base < kDmacChSize) {
            s.chan[c][((phys - base) >> 4) & 15] = value;
            if (c == 0 && phys == base && (value & kChcrStr)) try_deliver(ctx);
            return;
        }
    }
    if (phys - kDmacCtl < kDmacCtlSize) {
        s.dctl[((phys - kDmacCtl) >> 4) & 15] = value;
        return;
    }
    switch (phys) {
    case 0x1000F200u:
        s.mscom = value;
        return;
    case 0x1000F220u:
        s.msflg |= value;
        return;
    case 0x1000F230u:
        s.smflg &= ~value;
        return;
    case 0x1000F240u:
        s.ctrl = value;
        return;
    case 0x1000F260u:
        s.bd6 = value;
        return;
    default:
        return;
    }
}

u32 dmac_pending() {
    const u32 d = S().dstat;
    return d & (d >> 16) & 0xFFFFu;
}

void dmac_ack(int channel) { S().dstat &= ~(1u << (channel & 15)); }

bool dmac_set_mask(int channel, bool enabled) {
    State& s = S();
    const u32 bit = 1u << (16 + (channel & 15));
    const bool old = (s.dstat & bit) != 0;
    if (enabled)
        s.dstat |= bit;
    else
        s.dstat &= ~bit;
    return old;
}

// ------------------------------------------------------------------------ IOP side
u8* iop_ram() { return iop::ram_data(); }

std::size_t pending_packets() { return S().to_ee.size(); }

void iop_sync(Ctx* ctx) {
    iop::pad_sync(ctx);
    iop::audsrv_sync(ctx);
}

u64 iop_next_event() { return iop::audsrv_next_event(false); }

u64 iop_next_wake() { return iop::audsrv_next_event(true); }

void reset() {
    S() = State{};
    std::memset(iop::ram_data(), 0, kIopRamSize);
    iop::log_clear();
    iop::servers_reset();
}

}  // namespace sif
}  // namespace ps2
