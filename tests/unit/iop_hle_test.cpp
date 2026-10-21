// M3.3 HLE IOP servers, driven the way ps2sdk's EE clients drive them (packets written into EE
// RAM and sent with SifSetDma, as in sif_test.cpp): the cdvdfsv S-command clock (fixed, BCD),
// LOADFILE against the HLE module table (servers appear only once their module is loaded;
// unknown modules fail with KE_NOFILE), and padman in both libpad protocols with the pad areas
// read back exactly as libpad reads them (newer half by frame counter). Expected values come
// from ps2sdk's libpad/libcdvd/loadfile sources and its open padman IRX, written independently
// of the code under test.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <string>

#include "ps2/clock.h"
#include "ps2/events.h"
#include "ps2/iop/audio.h"
#include "ps2/iop/pad.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/sif.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"

using namespace recomp;
using namespace recomp::rt;
namespace sif = ps2::sif;
namespace pad = ps2::iop::pad;

namespace {

struct Env {
    Ctx* ctx = ctx_create();
    Env() { ps2::kernel_reset(); }
    ~Env() {
        pad::set_input_source(nullptr, nullptr);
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
constexpr u32 kPadArea = 0x00230000u; // libpad padBuf[256], 64-byte aligned
constexpr u32 kPadArea1 = 0x00230100u;
constexpr u32 kOpenSlot = 0x00231000u;

void clear_packet(Ctx* c) {
    for (u32 i = 0; i < 64; i += 4) mem_write32(c, kPkt + i, 0);
}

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

void ack(Ctx* c) {
    mem_write32(c, 0x1000E010u, 1u << 5);
    sif::set_dchain(c);
}

void init_sif(Ctx* c) {
    sif::dmac_set_mask(5, true);
    sif::set_dchain(c);
    clear_packet(c);
    mem_write32(c, kPkt + 16, kPktBuf);
    REQUIRE(send(c, sif::kCmdInitCmd, 20) != 0);
    clear_packet(c);
    mem_write32(c, kPkt + 12, 1);
    REQUIRE(send(c, sif::kCmdInitCmd, 16) != 0);
    mem_write32(c, kPktBuf, 0);
    ack(c);
}

struct Client {
    u32 sd = 0;
    u32 buf = 0;
};

Client bind(Ctx* c, u32 sid) {
    clear_packet(c);
    mem_write32(c, kPkt + 20, kPkt);
    mem_write32(c, kPkt + 28, kCd);
    mem_write32(c, kPkt + 32, sid);
    REQUIRE(send(c, sif::kCmdRpcBind, 64) != 0);
    REQUIRE(mem_read32(c, kPktBuf + 32) == sif::kCmdRpcBind);
    Client cl{mem_read32(c, kPktBuf + 36), mem_read32(c, kPktBuf + 40)};
    ack(c);
    return cl;
}

/// sceSifCallRpc(cd, fno, 0, kArg, send, kRecv, recv): the reply lands at kRecv.
void call(Ctx* c, const Client& cl, u32 fno, u32 send_size, u32 recv_size) {
    for (u32 i = 0; i < recv_size; i += 4) mem_write32(c, kRecv + i, 0xEEEEEEEEu);
    clear_packet(c);
    mem_write32(c, kPkt + 20, kPkt);
    mem_write32(c, kPkt + 28, kCd);
    mem_write32(c, kPkt + 32, fno);
    mem_write32(c, kPkt + 36, send_size);
    mem_write32(c, kPkt + 40, kRecv);
    mem_write32(c, kPkt + 44, recv_size);
    mem_write32(c, kPkt + 48, 1);
    mem_write32(c, kPkt + 52, cl.sd);
    REQUIRE(send(c, sif::kCmdRpcCall, 64, kArg, cl.buf, send_size) != 0);
    ack(c);
}

s32 recv_word(Ctx* c, u32 index) { return static_cast<s32>(mem_read32(c, kRecv + 4 * index)); }

void put_string(Ctx* c, u32 at, const char* s) {
    for (u32 i = 0; i <= std::strlen(s); ++i) mem_write8(c, at + i, static_cast<u8>(s[i]));
}

/// SifLoadModule(path): {arg_len, modres, path[252], args[252]} -> {result, modres}.
s32 load_module(Ctx* c, const Client& lf, const char* path, s32* modres = nullptr) {
    for (u32 i = 0; i < 512; i += 4) mem_write32(c, kArg + i, 0);
    put_string(c, kArg + 8, path);
    call(c, lf, 0, 512, 8);
    if (modres) *modres = recv_word(c, 1);
    return recv_word(c, 0);
}

/// A libpad command: 128-byte buffer, command in word 0, words 1.. as given; reply 128 bytes.
void pad_cmd(Ctx* c, const Client& p, u32 cmd, u32 w1 = 0, u32 w2 = 0, u32 w3 = 0, u32 w4 = 0) {
    for (u32 i = 0; i < 128; i += 4) mem_write32(c, kArg + i, 0);
    mem_write32(c, kArg + 0, cmd);
    mem_write32(c, kArg + 4, w1);
    mem_write32(c, kArg + 8, w2);
    mem_write32(c, kArg + 12, w3);
    mem_write32(c, kArg + 16, w4);
    call(c, p, 1, 128, 128);
}

/// libpad padGetDmaStrOld / padGetDmaStrNew: the half with the larger frame.
u32 newest_old(Ctx* c, u32 area) {
    return mem_read32(c, area) < mem_read32(c, area + 64) ? area + 64 : area;
}
u32 newest_new(Ctx* c, u32 area) {
    return mem_read32(c, area + 0x58) < mem_read32(c, area + 128 + 0x58) ? area + 128 : area;
}

/// Runs the per-field work at the start of field k.
void field(Ctx* c, u64 k) {
    c->cycles = ps2::clock::vblank_start_cycle(k);
    sif::iop_sync(c);
}

}  // namespace

// ------------------------------------------------------------------------------ cdvdfsv
TEST_CASE("iop: sceCdReadClock answers the fixed clock 2000-01-01 00:00:00 in BCD") {
    Env e;
    Ctx* c = e.ctx;
    init_sif(c);
    const Client cd = bind(c, sif::kServerCdvdScmd);  // registered from boot
    REQUIRE(cd.sd != 0);
    call(c, cd, 1, 0, 16);  // CD_SCMD_READCLOCK
    CHECK(recv_word(c, 0) == 1);
    // sceCdCLOCK {stat, second, minute, hour, pad, day, month, year}
    const u8 want[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00};
    for (u32 i = 0; i < 8; ++i) {
        CAPTURE(i);
        CHECK(mem_read8(c, kRecv + 4 + i) == want[i]);
    }
    // Same answer every time (no wall clock).
    call(c, cd, 1, 0, 16);
    CHECK(mem_read32(c, kRecv + 4) == 0u);
    CHECK(mem_read32(c, kRecv + 8) == 0x00010100u);
    // An S-command that is not modelled answers result 0 (e.g. GETDISKTYPE: SCECdNODISC).
    call(c, cd, 3, 0, 4);
    CHECK(recv_word(c, 0) == 0);
}

// ----------------------------------------------------------------------------- loadfile
TEST_CASE("iop: LOADFILE resolves rom0:/host: names against the HLE table and registers servers") {
    Env e;
    Ctx* c = e.ctx;
    init_sif(c);
    const Client lf = bind(c, sif::kServerLoadfile);
    REQUIRE(lf.sd != 0);
    // padman's servers do not exist before its module is loaded (libpad would keep retrying).
    CHECK(bind(c, sif::kServerPadOld1).sd == 0);
    CHECK(bind(c, sif::kServerPadNew1).sd == 0);

    s32 modres = -1;
    const s32 sio = load_module(c, lf, "rom0:SIO2MAN", &modres);
    CHECK(sio > 0);
    CHECK(modres == 0);  // MODULE_RESIDENT_END
    const s32 pm = load_module(c, lf, "rom0:PADMAN", &modres);
    CHECK(pm > 0);
    CHECK(pm != sio);
    CHECK(modres == 0);
    CHECK(load_module(c, lf, "rom0:PADMAN") == pm);  // one resident instance
    CHECK(bind(c, sif::kServerPadOld1).sd != 0);
    CHECK(bind(c, sif::kServerPadOld2).sd != 0);
    CHECK(bind(c, sif::kServerPadNew1).sd == 0);  // rom0:PADMAN is the old protocol only

    // Not in the table: fails like a missing module file (KE_NOFILE), servers stay absent.
    CHECK(load_module(c, lf, "rom0:MTAPMAN") == -203);
    CHECK(load_module(c, lf, "rom0:MCMAN") > 0);  // M4.3: an HLE module (DECISIONS #58)
    CHECK(load_module(c, lf, "rom0:FONTM") == -203);
    CHECK(load_module(c, lf, "host:audsrv2.irx") == -203);
    // A bare ROM entry name is only a ROM entry on rom0:.
    CHECK(load_module(c, lf, "host:PADMAN") == -203);
    // ps2sdk's padman.irx (freepad, XPADMAN protocol) from any device, any case, ISO version.
    CHECK(load_module(c, lf, "cdrom0:\\IRX\\PADMAN.IRX;1") > 0);
    CHECK(bind(c, sif::kServerPadNew1).sd != 0);
    CHECK(bind(c, sif::kServerPadNew2).sd != 0);
    CHECK(load_module(c, lf, "host:sio2man.irx") == sio);

    // SearchModuleByName finds loaded HLE modules only.
    for (u32 i = 0; i < 512; i += 4) mem_write32(c, kArg + i, 0);
    put_string(c, kArg + 8, "padman");
    call(c, lf, 9, 512, 4);
    CHECK(recv_word(c, 0) == pm);
    put_string(c, kArg + 8, "mtapman");
    call(c, lf, 9, 512, 4);
    CHECK(recv_word(c, 0) == -202);  // KE_UNKNOWN_MODULE
    // GET_VERSION; an unmodelled function (MOD_BUF_LOAD) answers KE_ERROR.
    call(c, lf, 0xFF, 0, 4);
    CHECK(mem_read32(c, kRecv) == 0x30303133u);
    call(c, lf, 6, 512, 8);
    CHECK(recv_word(c, 0) == -1);

    // A kernel reset forgets loaded modules and their servers.
    ps2::kernel_reset();
    init_sif(c);
    CHECK(bind(c, sif::kServerPadOld1).sd == 0);
    CHECK(bind(c, sif::kServerCdvdScmd).sd != 0);
}

// ------------------------------------------------------------------------------ padman
namespace {
u16 g_pressed = 0;
u8 g_axes[4] = {0x80, 0x80, 0x80, 0x80};  // lx ly rx ry
u64 g_asked_frame = 0;
int g_asked_port = -1;
pad::PortState source(int port, u64 frame, void*) {
    g_asked_port = port;
    g_asked_frame = frame;
    pad::PortState s;
    s.buttons = g_pressed;
    s.lx = g_axes[0];
    s.ly = g_axes[1];
    s.rx = g_axes[2];
    s.ry = g_axes[3];
    return s;
}
}  // namespace

TEST_CASE("iop: padman rom0:PADMAN protocol - open, STABLE, no buttons, commands complete next field") {
    Env e;
    Ctx* c = e.ctx;
    init_sif(c);
    const Client lf = bind(c, sif::kServerLoadfile);
    REQUIRE(load_module(c, lf, "rom0:SIO2MAN") > 0);
    REQUIRE(load_module(c, lf, "rom0:PADMAN") > 0);
    const Client p = bind(c, sif::kServerPadOld1);
    REQUIRE(p.sd != 0);
    c->cycles = ps2::clock::vblank_start_cycle(3) + 10;

    // padPortOpen: libpad fills both halves with EXECCMD/BUSY/0xFF first.
    for (u32 i = 0; i < 128; ++i) mem_write8(c, kPadArea + i, 0xFF);
    for (u32 h = 0; h < 2; ++h) {
        mem_write32(c, kPadArea + 64 * h, 0);
        mem_write8(c, kPadArea + 64 * h + 4, 5);
        mem_write8(c, kPadArea + 64 * h + 5, 2);
    }
    pad_cmd(c, p, 0x80000100u, 0, 0, 0, kPadArea);  // OPEN_OLD port 0 slot 0
    CHECK(recv_word(c, 3) == 1);
    CHECK(recv_word(c, 5) != 0);  // padBuf (IOP)
    u32 h = newest_old(c, kPadArea);
    CHECK(mem_read8(c, h + 4) == 6);  // PAD_STATE_STABLE
    CHECK(mem_read8(c, h + 5) == 0);  // PAD_RSTAT_COMPLETE
    // padRead: data[length]; ok 0, mode 0x41 (digital), btns 0xFFFF (nothing pressed).
    CHECK(mem_read32(c, h + 0x28) == 32u);
    CHECK(mem_read8(c, h + 8) == 0x00);
    CHECK(mem_read8(c, h + 9) == 0x41);
    CHECK(mem_read16(c, h + 10) == 0xFFFFu);
    CHECK(mem_read32(c, h + 12) == 0x80808080u);  // sticks centred
    // The other half was written too, with a smaller frame and the same state.
    const u32 other = h == kPadArea ? kPadArea + 64 : kPadArea;
    CHECK(mem_read32(c, other) + 1 == mem_read32(c, h));
    CHECK(mem_read8(c, other + 4) == 6);

    pad_cmd(c, p, 0x8000010Bu);  // GET_PORTMAX
    CHECK(recv_word(c, 3) == 2);
    pad_cmd(c, p, 0x8000010Cu, 0);  // GET_SLOTMAX(0)
    CHECK(recv_word(c, 3) == 1);
    // padInfoMode: mode table {4, 7}, current id 4 (digital).
    pad_cmd(c, p, 0x80000104u, 0, 0, 4, static_cast<u32>(-1));
    CHECK(recv_word(c, 5) == 2);
    pad_cmd(c, p, 0x80000104u, 0, 0, 4, 0);
    CHECK(recv_word(c, 5) == 4);
    pad_cmd(c, p, 0x80000104u, 0, 0, 4, 1);
    CHECK(recv_word(c, 5) == 7);  // PAD_TYPE_DUALSHOCK
    pad_cmd(c, p, 0x80000104u, 0, 0, 1, 0);
    CHECK(recv_word(c, 5) == 4);

    // padSetMainMode(DUALSHOCK, LOCK): result 1; libpad then marks the newest half BUSY and
    // padGetState answers EXECCMD until padman's next write.
    pad_cmd(c, p, 0x80000105u, 0, 0, 5, 3);  // no mode 5: padSetMainMode answers 0
    CHECK(recv_word(c, 5) == 0);
    pad_cmd(c, p, 0x80000105u, 0, 0, 1, 3);
    CHECK(recv_word(c, 5) == 1);
    h = newest_old(c, kPadArea);
    mem_write8(c, h + 5, 2);
    field(c, 3);  // same field: nothing new is written
    CHECK(newest_old(c, kPadArea) == h);
    CHECK(mem_read8(c, h + 5) == 2);
    field(c, 4);
    const u32 h2 = newest_old(c, kPadArea);
    CHECK(h2 != h);
    CHECK(mem_read8(c, h2 + 4) == 6);
    CHECK(mem_read8(c, h2 + 5) == 0);
    CHECK(mem_read8(c, h2 + 9) == 0x73);  // DualShock, 3 halfwords
    pad_cmd(c, p, 0x80000104u, 0, 0, 1, 0);
    CHECK(recv_word(c, 5) == 7);
    pad_cmd(c, p, 0x80000104u, 0, 0, 2, 0);  // PAD_MODECUREXID != 0: has actuators
    CHECK(recv_word(c, 5) != 0);
    // padInfoAct(-1) = 2 actuators; padInfoPressMode: button mask 0x3FFFF; padEnterPressMode.
    pad_cmd(c, p, 0x80000102u, 0, 0, static_cast<u32>(-1), 0);
    CHECK(recv_word(c, 5) == 2);
    pad_cmd(c, p, 0x80000108u, 0, 0);
    CHECK(recv_word(c, 3) == 0x3FFFF);
    pad_cmd(c, p, 0x80000109u, 0, 0, 0xFFF);
    CHECK(recv_word(c, 4) == 1);
    pad_cmd(c, p, 0x80000107u, 0, 0);  // SET_ACTALIGN
    CHECK(recv_word(c, 5) == 1);

    // The button source is asked once per field with the field number; pressed = active low.
    g_pressed = pad::kCross | pad::kLeft;
    g_axes[0] = 0x10;  // lx
    g_axes[1] = 0x20;  // ly
    g_axes[2] = 0xE0;  // rx
    g_axes[3] = 0xF0;  // ry
    pad::set_input_source(source, nullptr);
    field(c, 5);
    CHECK(g_asked_port == 0);
    CHECK(g_asked_frame == 5u);
    const u32 h3 = newest_old(c, kPadArea);
    CHECK(mem_read8(c, h3 + 9) == 0x79);  // pressure mode
    CHECK(mem_read16(c, h3 + 10) == static_cast<u16>(~(pad::kCross | pad::kLeft)));
    CHECK(mem_read8(c, h3 + 8 + 8 + 1) == 0xFF);  // left pressure
    CHECK(mem_read8(c, h3 + 8 + 8 + 6) == 0xFF);  // cross pressure
    CHECK(mem_read8(c, h3 + 8 + 8 + 0) == 0x00);  // right released
    // Sticks in padButtonStatus order rjoy_h, rjoy_v, ljoy_h, ljoy_v (DualShock mode).
    CHECK(mem_read8(c, h3 + 12) == 0xE0);
    CHECK(mem_read8(c, h3 + 13) == 0xF0);
    CHECK(mem_read8(c, h3 + 14) == 0x10);
    CHECK(mem_read8(c, h3 + 15) == 0x20);
    g_axes[0] = g_axes[1] = g_axes[2] = g_axes[3] = 0x80;

    // The per-field write is wired into the event service (every VBLANK start is an event).
    g_pressed = 0;
    c->cycles = ps2::clock::vblank_start_cycle(6);
    ps2::events_service(c);
    CHECK(g_asked_frame == 6u);
    CHECK(mem_read16(c, newest_old(c, kPadArea) + 10) == 0xFFFFu);

    // Port 1 has no controller: the open succeeds, the state is DISCONN.
    pad_cmd(c, p, 0x80000100u, 1, 0, 0, kPadArea1);
    CHECK(recv_word(c, 3) == 1);
    CHECK(mem_read8(c, newest_old(c, kPadArea1) + 4) == 0);
    // No multitap: slot 1 cannot be opened.
    pad_cmd(c, p, 0x80000100u, 0, 1, 0, kPadArea1);
    CHECK(recv_word(c, 3) == 0);
    // CLOSE stops the writes.
    pad_cmd(c, p, 0x8000010Du, 0, 0, 0, 1);
    CHECK(recv_word(c, 3) == 1);
    const u32 frame_before = mem_read32(c, newest_old(c, kPadArea));
    field(c, 7);
    CHECK(mem_read32(c, newest_old(c, kPadArea)) == frame_before);
}

TEST_CASE("iop: padman XPADMAN protocol - INIT, open, the 128-byte pad area libpad reads directly") {
    Env e;
    Ctx* c = e.ctx;
    init_sif(c);
    const Client lf = bind(c, sif::kServerLoadfile);
    REQUIRE(load_module(c, lf, "rom0:XSIO2MAN") > 0);
    REQUIRE(load_module(c, lf, "rom0:XPADMAN") > 0);
    CHECK(bind(c, sif::kServerPadOld1).sd == 0);
    const Client p = bind(c, sif::kServerPadNew1);
    REQUIRE(p.sd != 0);
    c->cycles = ps2::clock::vblank_start_cycle(1);

    pad_cmd(c, p, 0x10, 0, 0, 0, kOpenSlot);  // INIT(statBuf)
    CHECK(recv_word(c, 3) == 1);
    pad_cmd(c, p, 0x12);  // GET_MODVER: padGetModVersion = _irx_id.v of IRX_ID("padman", 3, 6)
    CHECK(recv_word(c, 3) == 0x0306);
    pad_cmd(c, p, 0x01, 0, 0, 0, kPadArea);  // OPEN
    CHECK(recv_word(c, 3) == 1);
    // padGetConnection: openSlots[0] bit 0 in the newer open_slot half.
    const u32 os = mem_read32(c, kOpenSlot) < mem_read32(c, kOpenSlot + 128) ? kOpenSlot + 128 : kOpenSlot;
    CHECK((mem_read32(c, os + 4) & 1u) == 1u);
    CHECK((mem_read32(c, os + 8) & 1u) == 0u);

    const u32 h = newest_new(c, kPadArea);
    CHECK(mem_read8(c, h + 0x70) == 6);  // state STABLE
    CHECK(mem_read8(c, h + 0x71) == 0);  // reqState COMPLETE
    CHECK(mem_read8(c, h + 0x72) == 1);  // currentTask = TASK_UPDATE_PAD (padInfoMode needs it)
    CHECK(mem_read8(c, h + 0x64) == 2);  // modeConfig READY
    CHECK(mem_read8(c, h + 0x65) == 0x41);
    CHECK(mem_read8(c, h + 0x68) == 2);  // nrOfModes
    CHECK(mem_read16(c, h + 0x50) == 4);
    CHECK(mem_read16(c, h + 0x52) == 7);
    CHECK(mem_read8(c, h + 0x6A) == 2);  // nrOfActuators
    CHECK(mem_read8(c, h + 0x6E) == 0);  // lock: 0 until a padSetMainMode
    CHECK(mem_read32(c, h + 0x60) == 32u);
    CHECK(mem_read8(c, h + 1) == 0x41);
    CHECK(mem_read16(c, h + 2) == 0xFFFFu);

    // The source's sticks show only in DualShock mode: digital reports them centred.
    g_pressed = pad::kStart;
    g_axes[0] = 0x00;
    g_axes[1] = 0xFF;
    g_axes[2] = 0x40;
    g_axes[3] = 0xC0;
    pad::set_input_source(source, nullptr);
    field(c, 2);
    const u32 hd = newest_new(c, kPadArea);
    CHECK(hd != h);
    CHECK(mem_read16(c, hd + 2) == static_cast<u16>(~pad::kStart));
    CHECK(mem_read32(c, hd + 4) == 0x80808080u);
    pad_cmd(c, p, 0x06, 0, 0, 1, 3);  // SET_MMODE dualshock, lock
    CHECK(recv_word(c, 5) == 1);
    field(c, 3);
    const u32 h2 = newest_new(c, kPadArea);
    CHECK(h2 == h);
    CHECK(mem_read8(c, h2 + 0x65) == 0x73);
    CHECK(mem_read16(c, h2 + 2) == static_cast<u16>(~pad::kStart));
    CHECK(mem_read8(c, h2 + 4) == 0x40);  // rjoy_h
    CHECK(mem_read8(c, h2 + 5) == 0xC0);  // rjoy_v
    CHECK(mem_read8(c, h2 + 6) == 0x00);  // ljoy_h
    CHECK(mem_read8(c, h2 + 7) == 0xFF);  // ljoy_v
    CHECK(mem_read8(c, h2 + 8) == 0x00);  // no pressure bytes outside pressure mode
    g_pressed = 0;
    g_axes[0] = g_axes[1] = g_axes[2] = g_axes[3] = 0x80;
    CHECK(mem_read8(c, h2 + 0x69) == 1);  // modeCurOffs -> modeTable[1] = 7
    CHECK(mem_read8(c, h2 + 0x6E) == 3);  // locked
    // padSetMainMode: a mode the pad does not have answers 0 and changes nothing; the lock only
    // locks the pad's ANALOG button, so a locked pad still switches when the program asks.
    pad_cmd(c, p, 0x06, 0, 0, 2, 3);
    CHECK(recv_word(c, 5) == 0);
    field(c, 4);
    CHECK(mem_read8(c, newest_new(c, kPadArea) + 0x65) == 0x73);
    pad_cmd(c, p, 0x06, 0, 0, 0, 3);
    CHECK(recv_word(c, 5) == 1);
    field(c, 5);
    CHECK(mem_read8(c, newest_new(c, kPadArea) + 0x65) == 0x41);  // digital
    CHECK(mem_read8(c, newest_new(c, kPadArea) + 0x6E) == 3);
    pad_cmd(c, p, 0x0C);  // GET_PORTMAX
    CHECK(recv_word(c, 3) == 2);
    pad_cmd(c, p, 0x0F);  // END
    CHECK(recv_word(c, 3) == 1);
}

// ------------------------------------------------------------------------------ audsrv (M4.2)
namespace {

constexpr u32 kAudsrv = 0x0870884Eu;
constexpr u32 kIopIrx = 0x00140000u;  // where SifExecModuleBuffer's heap copy would sit

/// A minimal IRX in IOP RAM: ELF header, PT 0x70000080 (.iopmod) and PT_LOAD program headers,
/// the IOPMOD record pointing at an IRX_ID {name, version} whose name pointer is relative to the
/// LOAD segment (as in ps2sdk's built audsrv.irx).
void put_irx(const char* name) {
    u8* r = sif::iop_ram();
    auto w32 = [&](u32 at, u32 v) {
        for (int i = 0; i < 4; ++i) r[kIopIrx + at + i] = static_cast<u8>(v >> (8 * i));
    };
    std::memset(r + kIopIrx, 0, 0x400);
    w32(0, 0x464C457Fu);
    w32(28, 52);                    // e_phoff
    w32(42, 32u | (2u << 16));      // e_phentsize = 32, e_phnum = 2
    w32(52, 0x70000080u);           // PT_SCE_IOPMOD
    w32(56, 0x74);                  // p_offset
    w32(84, 1);                     // PT_LOAD
    w32(88, 0x100);                 // p_offset
    w32(0x74, 0x40);                // IOPMOD moduleinfo = vaddr of the IRX_ID
    w32(0x100 + 0x40, 0x80);        // IRX_ID.name = vaddr 0x80
    w32(0x100 + 0x44, 0x104);       // version
    for (u32 i = 0; i <= std::strlen(name); ++i) r[kIopIrx + 0x100 + 0x80 + i] = static_cast<u8>(name[i]);
}

/// SifLoadModuleBuffer: {ptr, arg_len, unused[252], args[252]} -> {result, modres}.
s32 load_buffer(Ctx* c, const Client& lf, u32 iop_addr) {
    for (u32 i = 0; i < 512; i += 4) mem_write32(c, kArg + i, 0);
    mem_write32(c, kArg, iop_addr);
    call(c, lf, 6, 512, 8);
    return recv_word(c, 0);
}

/// Sends a CALL like `call` but does not acknowledge: the packet now in the EE command buffer is
/// whatever the IOP queued first.
void call_noack(Ctx* c, const Client& cl, u32 fno, u32 send_size, u32 recv_size) {
    for (u32 i = 0; i < recv_size; i += 4) mem_write32(c, kRecv + i, 0xEEEEEEEEu);
    clear_packet(c);
    mem_write32(c, kPkt + 20, kPkt);
    mem_write32(c, kPkt + 28, kCd);
    mem_write32(c, kPkt + 32, fno);
    mem_write32(c, kPkt + 36, send_size);
    mem_write32(c, kPkt + 40, kRecv);
    mem_write32(c, kPkt + 44, recv_size);
    mem_write32(c, kPkt + 48, 1);
    mem_write32(c, kPkt + 52, cl.sd);
    REQUIRE(send(c, sif::kCmdRpcCall, 64, kArg, cl.buf, send_size) != 0);
}

/// One-word audsrv call (call_rpc_1): {arg} -> {ret}.
s32 au_call(Ctx* c, const Client& a, u32 fno, s32 arg = 0) {
    mem_write32(c, kArg, static_cast<u32>(arg));
    call(c, a, fno, 4, 4);
    return recv_word(c, 0);
}

/// The EE's sifrpc answering the IOP: an RPC_END packet {.., cd, cid, sd} sent to the IOP.
void ee_rpc_end(Ctx* c, u32 cd, u32 cid, u32 sd) {
    clear_packet(c);
    mem_write32(c, kPkt + 28, cd);
    mem_write32(c, kPkt + 32, cid);
    mem_write32(c, kPkt + 36, sd);
    REQUIRE(send(c, sif::kCmdRpcEnd, 64) != 0);
}

u64 au_period_cycle(u64 k) { return k * ps2::iop::audio::kPeriodCycles; }

void period(Ctx* c, u64 k) {
    c->cycles = k * ps2::iop::audio::kPeriodCycles;
    sif::iop_sync(c);
}

}  // namespace

TEST_CASE("iop: loadfile - embedded padman / sio2man / mcman / mcserv IRXs by module name; ps2sdk's alternative file names") {
    // ps2sdk 3304cd8: IRX_ID("sio2man", 3, 17) (sio2man.c), IRX_ID("padman", 3, 6) (freepad.c, the
    // default build is XPADMAN), mcman "mcman_cex", mcserv "mcserv"; file names from the Makefiles'
    // IOP_BIN / IOP_BIN_ALTNAMES (mcman-2000.irx, padman-1300.irx = the old protocol, ...).
    Env e;
    Ctx* c = e.ctx;
    init_sif(c);
    const Client lf = bind(c, sif::kServerLoadfile);
    put_irx("sio2man");
    const s32 sio = load_buffer(c, lf, kIopIrx);
    CHECK(sio > 0);
    CHECK(load_module(c, lf, "rom0:XSIO2MAN") == sio);  // the same resident module
    CHECK(bind(c, sif::kServerPadNew1).sd == 0);
    put_irx("padman");
    const s32 pad = load_buffer(c, lf, kIopIrx);
    CHECK(pad > 0);
    CHECK(pad != sio);
    CHECK(bind(c, sif::kServerPadNew1).sd != 0);  // XPADMAN protocol
    CHECK(bind(c, sif::kServerPadNew2).sd != 0);
    CHECK(bind(c, sif::kServerPadOld1).sd == 0);
    CHECK(load_module(c, lf, "host:padman.irx") == pad);
    // SearchModuleByName finds it by its module-info name.
    for (u32 i = 0; i < 512; i += 4) mem_write32(c, kArg + i, 0);
    put_string(c, kArg + 8, "padman");
    call(c, lf, 9, 512, 4);
    CHECK(recv_word(c, 0) == pad);
    put_irx("mcman_cex");
    const s32 mcm = load_buffer(c, lf, kIopIrx);
    CHECK(mcm > 0);
    CHECK(load_module(c, lf, "host:mcman-2000.irx") == mcm);
    CHECK(load_module(c, lf, "cdrom0:\\IRX\\MCMAN-2000.IRX;1") == mcm);
    put_irx("mcserv");
    CHECK(load_buffer(c, lf, kIopIrx) > 0);
    CHECK(bind(c, sif::kServerMcserv).sd != 0);
    put_irx("sio2man_logger");
    CHECK(load_buffer(c, lf, kIopIrx) == sio);
    for (const char* f : {"host:freesio2.irx", "host:rsio2man.irx", "host:sio2man-nano.irx", "host:sio2man-2000.irx"})
        CHECK(load_module(c, lf, f) == sio);
    for (const char* f : {"host:freepad.irx", "host:padman-1400.irx", "host:padman-2000.irx", "host:rpadman.irx"})
        CHECK(load_module(c, lf, f) == pad);
    // padman-1300 / padman-old.irx is ps2sdk's rom0:PADMAN-compatible build: the old protocol.
    const s32 old = load_module(c, lf, "host:padman-1300.irx");
    CHECK(old > 0);
    CHECK(old != pad);
    CHECK(load_module(c, lf, "host:padman-old.irx") == old);
    CHECK(bind(c, sif::kServerPadOld1).sd != 0);
}

TEST_CASE("iop: audsrv - loaded from a file or an IRX buffer, wait_audio blocks until a period frees space") {
    Env e;
    Ctx* c = e.ctx;
    init_sif(c);
    const Client lf = bind(c, sif::kServerLoadfile);
    CHECK(bind(c, kAudsrv).sd == 0);  // not before audsrv.irx is loaded
    CHECK(load_module(c, lf, "rom0:LIBSD") > 0);
    put_irx("not-audsrv");
    CHECK(load_buffer(c, lf, kIopIrx) == -1);  // an IRX the HLE does not have
    put_irx("audsrv");
    const s32 id = load_buffer(c, lf, kIopIrx);
    CHECK(id > 0);
    CHECK(load_module(c, lf, "host:audsrv.irx") == id);  // the same resident module
    const Client a = bind(c, kAudsrv);
    REQUIRE(a.sd != 0);

    // INIT (64 bytes each way): the IOP first binds the EE's callback server, then answers.
    c->cycles = 1000;
    for (u32 i = 0; i < 64; i += 4) mem_write32(c, kArg + i, 0);
    call_noack(c, a, 0, 64, 64);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcBind);
    CHECK(mem_read32(c, kPktBuf + 32) == kAudsrv);           // sid
    const u32 cb_cd = mem_read32(c, kPktBuf + 28);           // the IOP's client data
    ack(c);                                                  // -> the INIT end packet
    CHECK(mem_read32(c, kPktBuf + 32) == sif::kCmdRpcCall);
    CHECK(recv_word(c, 0) == 0);
    ack(c);

    // 48000/16/2: ring 20480 bytes, 10240 of silence queued.
    CHECK(au_call(c, a, 0x1A) == 10240);  // AVAILABLE
    CHECK(au_call(c, a, 0x1B) == 10240);  // QUEUED
    mem_write32(c, kArg + 0, 8000);
    mem_write32(c, kArg + 4, 16);
    mem_write32(c, kArg + 8, 2);
    call(c, a, 3, 12, 4);
    CHECK(recv_word(c, 0) == -3);  // SET_FORMAT 8000 Hz: -AUDSRV_ERR_FORMAT_NOT_SUPPORTED
    // SET_VOLUME: audsrv.c accepts 0..MAX_VOLUME = 0x3FFF (spu.h), else AUDSRV_ERR_ARGS; the EE's
    // audsrv_set_volume(100) sends vol_values[25] = 0x3FFF, (50) vol_values[12] = 0x0BC2.
    CHECK(au_call(c, a, 7, 0x4000) == 5);
    CHECK(au_call(c, a, 7, -1) == 5);
    CHECK(au_call(c, a, 7, 0x0BC2) == 0);
    CHECK(au_call(c, a, 7, 0x3FFF) == 0);
    CHECK(au_call(c, a, 5, 30000) == 5);    // WAIT_AUDIO for more than the ring: AUDSRV_ERR_ARGS
    CHECK(au_call(c, a, 8, 20000) == 5);    // SET_THRESHOLD above half the ring
    CHECK(au_call(c, a, 0x17) == -3);       // LOAD_ADPCM: not supported
    // CDDA without a disc (cdrom.c): initialize_cdda fails with -AUDSRV_ERR_ARGS.
    CHECK(au_call(c, a, 0x0D) == -5);       // GET_NUMTRACKS: -AUDSRV_ERR_ARGS
    CHECK(au_call(c, a, 0x0E, 1) == -5);    // GET_TRACKOFFSET: -AUDSRV_ERR_ARGS
    CHECK(au_call(c, a, 0x09, 1) == 1);     // PLAY_CD: AUDSRV_ERR_NOT_INITIALIZED (positive)
    CHECK(au_call(c, a, 0x15) == -6);       // GET_CD_TYPE: -AUDSRV_ERR_NO_DISC

    // PLAY_AUDIO {bytes, data}: 2048 bytes -> 12288 queued, 8192 free.
    mem_write32(c, kArg, 2048);
    for (u32 i = 0; i < 2048; i += 4) mem_write32(c, kArg + 4 + i, 0x10001000u);
    call(c, a, 4, 4 + 2048, 4);
    CHECK(recv_word(c, 0) == 2048);
    // WAIT_AUDIO(12288): blocks; each period plays 512 frames = 2048 bytes.
    mem_write32(c, kArg, 12288);
    call(c, a, 5, 4, 4);
    CHECK(mem_read32(c, kRecv) == 0xEEEEEEEEu);  // no answer yet
    CHECK(sif::iop_next_wake() == au_period_cycle(1));
    period(c, 1);
    CHECK(mem_read32(c, kRecv) == 0xEEEEEEEEu);  // 10240 free
    period(c, 2);
    CHECK(recv_word(c, 0) == 0);  // 12288 free: answered
    CHECK(sif::iop_next_wake() == ps2::clock::kNever);  // nothing blocked, no callback armed
    CHECK(sif::iop_next_event() == au_period_cycle(3));
    const ps2::iop::audio::Stats st = ps2::iop::audio::stats();
    CHECK(st.used);
    CHECK(st.periods == 2u);  // emitted from the first played period on
    CHECK(st.underruns == 0u);
    ack(c);

    // The EE had no callback server yet: sd = NULL, the IOP binds again at the next period.
    ee_rpc_end(c, cb_cd, sif::kCmdRpcBind, 0);
    period(c, 3);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcBind);
    ee_rpc_end(c, cb_cd, sif::kCmdRpcBind, 0x00345600u);
    ack(c);
    // SET_THRESHOLD(2048): after the next period the IOP calls EE function 1 on that server.
    CHECK(au_call(c, a, 8, 2048) == 0);
    CHECK(sif::iop_next_wake() == au_period_cycle(4));
    period(c, 4);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcCall);
    CHECK(mem_read32(c, kPktBuf + 32) == 1u);           // AUDSRV_FILLBUF_CALLBACK
    CHECK(mem_read32(c, kPktBuf + 52) == 0x00345600u);  // the EE server
    ack(c);
    period(c, 5);  // the previous callback has not ended: none sent yet
    CHECK(sif::pending_packets() == 0u);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcCall);
    mem_write32(c, kPktBuf + 8, 0);
    // Its end arrives: the play thread that waited on rpc_sema sends the due callback at once
    // (rpc_client.c), not at the next period.
    ee_rpc_end(c, cb_cd, sif::kCmdRpcCall, 0);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcCall);
    CHECK(mem_read32(c, kPktBuf + 32) == 1u);
    ack(c);
    mem_write32(c, kPktBuf + 8, 0);
    ee_rpc_end(c, cb_cd, sif::kCmdRpcCall, 0);  // nothing was due meanwhile: nothing sent
    CHECK(sif::pending_packets() == 0u);
    CHECK(mem_read32(c, kPktBuf + 8) == 0u);
    period(c, 6);
    CHECK(mem_read32(c, kPktBuf + 8) == sif::kCmdRpcCall);
    ack(c);
    // Period 6 played the last 2048 bytes exactly (no underrun); period 7 finds the ring empty.
    CHECK(ps2::iop::audio::stats().underruns == 0u);
    period(c, 7);
    CHECK(ps2::iop::audio::stats().underruns == 1u);
    CHECK(ps2::iop::audio::stats().periods == 7u);
    // STOP_AUDIO: silence, no more underruns, the callback is off.
    CHECK(au_call(c, a, 6) == 0);
    period(c, 8);
    period(c, 9);
    const u64 before = 1;
    CHECK(ps2::iop::audio::stats().underruns == before);
    CHECK(sif::iop_next_wake() == ps2::clock::kNever);
    // QUIT: no more periods.
    CHECK(au_call(c, a, 1) == 0);
    CHECK(sif::iop_next_event() == ps2::clock::kNever);
}
