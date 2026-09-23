// SIF transport + HLE IOP (ps2/sif.h): packet header round trip, SIF/DMAC registers, and the
// sifcmd/sifrpc protocol as ps2sdk's EE client drives it — INIT_CMD, RPC bind to the fileio
// server, an RPC call to fileio write() reaching the captured console sink, unknown servers.
// The EE side is played by the test: packets are written into EE RAM and sent with SifSetDma
// exactly as ps2sdk's _SifSendCmd lays them out (sifcmd-common.h / sifrpc-common.h).
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <string>

#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/sif.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"

using namespace recomp;
using namespace recomp::rt;
namespace sif = ps2::sif;

namespace {

std::string g_out;
void capture(const char* bytes, std::size_t len) { g_out.append(bytes, len); }

struct Env {
    Ctx* ctx = ctx_create();
    Env() {
        ps2::kernel_reset();
        g_out.clear();
        ps2::mmio_set_sio_sink(capture);
    }
    ~Env() {
        ps2::mmio_flush(ctx);
        ps2::mmio_set_sio_sink(nullptr);
        ps2::kernel_reset();
        ctx_destroy(ctx);
    }
};

constexpr u32 kPktBuf = 0x00220000u;  // EE command receive buffer
constexpr u32 kPkt = 0x00221000u;     // outgoing packet
constexpr u32 kList = 0x00222000u;    // SifDmaTransfer_t list
constexpr u32 kCd = 0x00223000u;      // SifRpcClientData_t
constexpr u32 kRecv = 0x00224000u;    // RPC receive buffer
constexpr u32 kArg = 0x00225000u;     // RPC send buffer

void clear_packet(Ctx* c, u32 size = 64) {
    for (u32 i = 0; i < size; i += 4) mem_write32(c, kPkt + i, 0);
}

/// _SifSendCmd: optional extra block (src -> dest) then the packet to the IOP command buffer.
u32 send(Ctx* c, u32 cid, u32 psize, u32 extra_src = 0, u32 extra_dest = 0, u32 extra_size = 0) {
    mem_write32(c, kPkt + 0, psize | (extra_size << 8));
    mem_write32(c, kPkt + 4, extra_size ? extra_dest : 0);
    mem_write32(c, kPkt + 8, cid);
    u32 n = 0;
    if (extra_size) {
        mem_write32(c, kList + 0, extra_src);
        mem_write32(c, kList + 4, extra_dest);
        mem_write32(c, kList + 8, extra_size);
        mem_write32(c, kList + 12, 0);
        n = 1;
    }
    mem_write32(c, kList + n * 16 + 0, kPkt);
    mem_write32(c, kList + n * 16 + 4, sif::kIopCmdBuffer);
    mem_write32(c, kList + n * 16 + 8, psize);
    mem_write32(c, kList + n * 16 + 12, sif::kDmaErt | sif::kDmaIntO);
    return sif::set_dma(c, kList, static_cast<s32>(n + 1));
}

/// The EE side of sceSifInitCmd + sceSifInitRpc, then SIF0 re-armed.
void init_sif(Ctx* c) {
    REQUIRE((sif::get_reg(sif::kRegSmFlag) & sif::kStatCmdInit) != 0);
    REQUIRE(sif::get_reg(sif::kRegSubAddr) == sif::kIopCmdBuffer);
    sif::set_dchain(c);
    clear_packet(c);
    mem_write32(c, kPkt + 16, kPktBuf);
    REQUIRE(send(c, sif::kCmdInitCmd, 20) != 0);
    clear_packet(c);
    mem_write32(c, kPkt + 12, 1);  // opt = 1: RPC init
    REQUIRE(send(c, sif::kCmdInitCmd, 16) != 0);
    // The IOP answered SET_SREG(0, 1) into the EE buffer and raised channel 5.
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdSetSreg);
    CHECK((mem_read32(c, kPktBuf) & 0xFF) == 24u);
    CHECK(mem_read32(c, kPktBuf + 16) == 0u);
    CHECK(mem_read32(c, kPktBuf + 20) == 1u);
    CHECK((mem_read32(c, 0x1000E010u) & (1u << 5)) != 0);  // D_STAT CIS5
    mem_write32(c, 0x1000E010u, 1u << 5);                   // acknowledge (write 1 to clear)
    mem_write32(c, kPktBuf, 0);                             // the EE handler zeroes psize
    sif::set_dchain(c);
}

/// sceSifBindRpc: returns the server data address the IOP answered with.
u32 bind(Ctx* c, u32 sid) {
    clear_packet(c);
    mem_write32(c, kPkt + 16, 0x00000004u);  // rec_id
    mem_write32(c, kPkt + 20, kPkt);         // pkt_addr
    mem_write32(c, kPkt + 24, 7);            // rpc_id
    mem_write32(c, kPkt + 28, kCd);          // cd
    mem_write32(c, kPkt + 32, sid);
    REQUIRE(send(c, sif::kCmdRpcBind, 64) != 0);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcEnd);
    CHECK(mem_read32(c, kPktBuf + 20) == kPkt);                // pkt_addr echoed
    CHECK(mem_read32(c, kPktBuf + 28) == kCd);                 // cd echoed
    CHECK(mem_read32(c, kPktBuf + 32) == sif::kCmdRpcBind);    // which request ended
    const u32 sd = mem_read32(c, kPktBuf + 36);
    const u32 buf = mem_read32(c, kPktBuf + 40);
    CHECK((sd == 0) == (buf == 0));
    mem_write32(c, kCd + 20, buf);  // cd->buf, as _request_end stores it
    mem_write32(c, 0x1000E010u, 1u << 5);
    sif::set_dchain(c);
    return sd;
}

}  // namespace

TEST_CASE("sif: command header round trip") {
    u8 p[sif::kCmdPacketMax] = {};
    sif::CmdHeader h;
    h.psize = 0x40;
    h.dsize = 0x123456;
    h.dest = 0x00200000u;
    h.cid = sif::kCmdRpcCall;
    h.opt = 0xDEADBEEFu;
    sif::header_write(p, h);
    CHECK(sif::packet_word(p, 0) == (0x40u | (0x123456u << 8)));
    const sif::CmdHeader r = sif::header_read(p);
    CHECK(r.psize == h.psize);
    CHECK(r.dsize == h.dsize);
    CHECK(r.dest == h.dest);
    CHECK(r.cid == h.cid);
    CHECK(r.opt == h.opt);
    sif::packet_set_word(p, 9, 0x80000001u);
    CHECK(sif::packet_word(p, 9) == 0x80000001u);
}

TEST_CASE("sif: registers and the DMAC status register") {
    Env e;
    Ctx* c = e.ctx;
    // SMFLG reports a booted IOP with SIF and SIFCMD initialised; EE writes clear its bits.
    CHECK(mem_read32(c, 0x1000F230u) == (sif::kStatSifInit | sif::kStatCmdInit | sif::kStatBootEnd));
    sif::set_reg(sif::kRegSmFlag, sif::kStatBootEnd);
    CHECK((sif::get_reg(sif::kRegSmFlag) & sif::kStatBootEnd) == 0);
    // MSFLG: EE writes set bits.
    sif::set_reg(sif::kRegMsFlag, 0x10);
    sif::set_reg(sif::kRegMsFlag, 0x01);
    CHECK(mem_read32(c, 0x1000F220u) == 0x11u);
    // Kernel software registers.
    sif::set_reg(sif::kSysRegMainAddr, 0x00123450u);
    CHECK(sif::get_reg(sif::kSysRegMainAddr) == 0x00123450u);
    CHECK(sif::get_reg(sif::kSysRegRpcInit) == 0u);
    // D_STAT: mask bits toggle on write-1, status bits clear on write-1.
    mem_write32(c, 0x1000E010u, 1u << 21);
    CHECK(mem_read32(c, 0x1000E010u) == (1u << 21));
    CHECK(sif::dmac_set_mask(5, false));
    CHECK(mem_read32(c, 0x1000E010u) == 0u);
    // SIF0 CHCR is armed by SifSetDChain.
    CHECK((mem_read32(c, 0x1000C000u) & 0x100u) == 0);
    sif::set_dchain(c);
    CHECK((mem_read32(c, 0x1000C000u) & 0x100u) != 0);
    CHECK(sif::set_dma(c, 0, 0) == 0u);  // an empty transfer list fails
}

TEST_CASE("sif: IOP->EE packets wait for SIF0 to be armed and raise channel 5 one at a time") {
    Env e;
    Ctx* c = e.ctx;
    CHECK_FALSE(sif::dmac_set_mask(5, true));
    // Publish the buffer but do not arm SIF0 yet.
    clear_packet(c);
    mem_write32(c, kPkt + 16, kPktBuf);
    send(c, sif::kCmdInitCmd, 20);
    clear_packet(c);
    mem_write32(c, kPkt + 12, 1);
    send(c, sif::kCmdInitCmd, 16);
    send(c, sif::kCmdInitCmd, 16);
    CHECK(sif::pending_packets() == 2);
    CHECK(sif::dmac_pending() == 0u);
    sif::set_dchain(c);
    CHECK(sif::pending_packets() == 1);
    CHECK(sif::dmac_pending() == (1u << 5));
    CHECK((mem_read32(c, 0x1000C000u) & 0x100u) == 0);  // consumed the arming
    sif::dmac_ack(5);
    sif::set_dchain(c);
    CHECK(sif::pending_packets() == 0);
    CHECK(sif::dmac_pending() == (1u << 5));
}

TEST_CASE("sif: RPC bind + call to fileio write reaches the console sink") {
    Env e;
    Ctx* c = e.ctx;
    sif::dmac_set_mask(5, true);
    init_sif(c);
    const u32 sd = bind(c, sif::kServerFileio);
    REQUIRE(sd != 0);
    const u32 server_buf = mem_read32(c, kCd + 20);
    REQUIRE(server_buf != 0);

    // fioWrite(1, "hello, world\n", 13): an unaligned pointer, so the first `mis` bytes travel
    // inside the argument and the rest is read from EE memory.
    const char* text = "hello, world\n";
    const u32 ptr = 0x0022600Du;
    for (u32 i = 0; i < 13; ++i) mem_write8(c, ptr + i, static_cast<u8>(text[i]));
    const u32 mis = 16 - (ptr & 15);  // 3
    for (u32 i = 0; i < 32; i += 4) mem_write32(c, kArg + i, 0);
    mem_write32(c, kArg + 0, 1);
    mem_write32(c, kArg + 4, ptr);
    mem_write32(c, kArg + 8, 13);
    mem_write32(c, kArg + 12, mis);
    for (u32 i = 0; i < mis; ++i) mem_write8(c, kArg + 16 + i, static_cast<u8>(text[i]));
    mem_write32(c, kRecv, 0xFFFFFFFFu);

    clear_packet(c);
    mem_write32(c, kPkt + 16, 0x00010004u);  // rec_id
    mem_write32(c, kPkt + 20, kPkt);
    mem_write32(c, kPkt + 24, 8);
    mem_write32(c, kPkt + 28, kCd);
    mem_write32(c, kPkt + 32, 3);  // FIO_F_WRITE
    mem_write32(c, kPkt + 36, 32);
    mem_write32(c, kPkt + 40, kRecv);
    mem_write32(c, kPkt + 44, 4);
    mem_write32(c, kPkt + 48, 1);  // rmode: end packet + interrupt
    mem_write32(c, kPkt + 52, sd);
    REQUIRE(send(c, sif::kCmdRpcCall, 64, kArg, server_buf, 32) != 0);
    CHECK(g_out == "hello, world\n");
    // RPC_END for the call, with the 4-byte result written to the receive buffer first.
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcEnd);
    CHECK(mem_read32(c, kPktBuf + 28) == kCd);
    CHECK(mem_read32(c, kPktBuf + 32) == sif::kCmdRpcCall);
    CHECK((mem_read32(c, kPktBuf) >> 8) == 4u);  // dsize
    CHECK(mem_read32(c, kPktBuf + 4) == kRecv);   // dest
    CHECK(mem_read32(c, kRecv) == 13u);
    CHECK(sif::dmac_pending() == (1u << 5));

    // A partial line stays buffered until '\n' (same line buffer as SIO).
    mem_write32(c, 0x1000E010u, 1u << 5);
    sif::set_dchain(c);
    for (u32 i = 0; i < 16; ++i) mem_write8(c, 0x00226100u + i, static_cast<u8>("ab"[i % 2]));
    mem_write32(c, kArg + 4, 0x00226100u);
    mem_write32(c, kArg + 8, 2);
    mem_write32(c, kArg + 12, 0);
    mem_write32(c, kPkt + 48, 0);  // rmode 0: no end function, no waiter
    mem_write32(c, kPkt + 20, 0x00227000u);
    mem_write32(c, 0x00227000u, 0x11111111u);
    REQUIRE(send(c, sif::kCmdRpcCall, 64, kArg, server_buf, 32) != 0);
    CHECK(g_out == "hello, world\n");
    ps2::mmio_flush(c);
    CHECK(g_out == "hello, world\nab");
    // rmode 0: the end packet overwrote the client's packet (rpc_id = rec_id = 0) and no
    // channel-5 interrupt was raised.
    CHECK(mem_read32(c, 0x00227000u + 8) == sif::kCmdRpcEnd);
    CHECK(mem_read32(c, 0x00227000u + 16) == 0u);
    CHECK(mem_read32(c, 0x00227000u + 24) == 0u);
    CHECK(sif::dmac_pending() == 0u);
    CHECK(mem_read32(c, kRecv) == 2u);
}

TEST_CASE("sif: an unknown RPC server id binds to NULL; iopheap loads fail cleanly") {
    Env e;
    Ctx* c = e.ctx;
    sif::dmac_set_mask(5, true);
    init_sif(c);
    CHECK(bind(c, 0x80000999u) == 0u);
    const u32 sd = bind(c, sif::kServerIopHeap);
    REQUIRE(sd != 0);
    const u32 server_buf = mem_read32(c, kCd + 20);
    // SifAllocIopHeap(256) then SifLoadIopHeap("rom:ROMVER") -> -ENOENT.
    auto call = [&](u32 fno, u32 send_size) {
        clear_packet(c);
        mem_write32(c, kPkt + 20, kPkt);
        mem_write32(c, kPkt + 28, kCd);
        mem_write32(c, kPkt + 32, fno);
        mem_write32(c, kPkt + 36, send_size);
        mem_write32(c, kPkt + 40, kRecv);
        mem_write32(c, kPkt + 44, 4);
        mem_write32(c, kPkt + 48, 1);
        mem_write32(c, kPkt + 52, sd);
        REQUIRE(send(c, sif::kCmdRpcCall, 64, kArg, server_buf, send_size) != 0);
        mem_write32(c, 0x1000E010u, 1u << 5);
        sif::set_dchain(c);
        return mem_read32(c, kRecv);
    };
    mem_write32(c, kArg, 256);
    const u32 a = call(1, 16);
    CHECK(a != 0u);
    mem_write32(c, kArg, 100);
    const u32 b = call(1, 16);
    CHECK(b == a + 256u);  // 256-byte units
    mem_write32(c, kArg, a);
    const char* path = "rom:ROMVER";
    for (u32 i = 0; i <= std::strlen(path); ++i) mem_write8(c, kArg + 4 + i, static_cast<u8>(path[i]));
    CHECK(static_cast<s32>(call(3, 272)) == -2);
}
