// HLE padman: the pad RPC servers and the per-field pad-area DMA (M3.3; input side ps2/iop/pad.h).
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk ee/rpc/pad/src/libpad.c
// (the EE client: which server ids it binds, one RPC function number 1 with the command in word
// 0, which reply word it reads per command, the two pad-area layouts and how padGetState /
// padRead / padInfoMode pick the newer half by its frame counter) and ps2sdk iop/input/padman
// (the open IRX padman, built as XPADMAN or as the rom0:PADMAN-compatible variant: reply words
// per command, the EE data it DMAs every VBLANK, data[0] = 0 / data[1] = mode id / data[2..3] =
// buttons active-low / length 32, mode config and task values). Play! Iop_PadMan.cpp was read
// for comparison only.
//
// Two protocols, told apart by the command word (disjoint ranges):
//   rom0:PADMAN ("old", servers 0x8000010F/0x8000011F): commands 0x80000100..0x8000010E; a 64-byte
//     pad area half {frame, state, reqState, ok, pad, data[32], length, ...}; padInfoMode goes
//     through RPC.
//   XPADMAN / ps2sdk padman.irx ("new", 0x80000100/0x80000101): commands 0x01..0x12; a 128-byte
//     half (pad_data_new) that padInfoMode/padInfoAct read directly, plus INIT's open-slot area.
// The pad area holds two halves; every write goes to the other half with frame + 1, so a
// reqState BUSY the EE wrote into the newer half (libpad does after SetMainMode & co.) is
// superseded by COMPLETE one field later: commands complete within one field.
#include <cstdio>
#include <cstring>

#include "iop_internal.h"
#include "ps2/clock.h"
#include "ps2/iop/pad.h"

namespace ps2::iop {

namespace {

using pad::kPorts;

// libpad / padman constants.
constexpr u8 kStateDisconn = 0x00;
constexpr u8 kStateStable = 0x06;
constexpr u8 kReqComplete = 0x00;
constexpr u8 kModeConfigNoPad = 0, kModeConfigReady = 2;
constexpr u8 kTaskUpdatePad = 1;
constexpr u8 kModelDualShock2 = 3;
constexpr u16 kTypeDigital = 4, kTypeDualShock = 7;
constexpr u8 kIdDigital = 0x41, kIdDualShock = 0x73, kIdPressure = 0x79;
constexpr u32 kButtonMaskDs2 = 0x3FFFF;  // every button pressure-sensitive (padInfoPressMode)
constexpr u32 kActuators = 2;
constexpr u32 kModVersion = 0x0306;  // padGetModVersion: _irx_id.v of IRX_ID("padman", 3, 6) (freepad.c)
constexpr u32 kIopPadBuf = 0x000F0000u;  // IOP address reported as each port's padBuf (unused)

enum class Proto { None, Old, New };

struct Port {
    bool open = false;
    Proto proto = Proto::None;
    u32 area = 0;   // EE address of the pad area (two halves)
    u32 frame = 0;  // frame counter of the last half written
    u64 written_field = ~0ull;  // field of the last write (OPEN writes too)
    // Device state (port 0: a DualShock 2; see ps2/iop/pad.h).
    bool analog = false;
    bool pressure = false;
    u8 lock = 0;  // the last padSetMainMode lock argument (padman: 0 until one; reported as is)
};

struct PadState {
    Port port[kPorts];
    u32 stat_area = 0;  // new protocol: INIT's open-slot area (two 128-byte halves)
    u32 stat_frame = 0;
    u64 last_field = ~0ull;
};

PadState& P() {
    static PadState s;
    return s;
}

pad::InputSource g_source = nullptr;
void* g_source_user = nullptr;

bool connected(int port) { return port == 0; }

u8 mode_id(const Port& p) {
    if (!p.analog) return kIdDigital;
    return p.pressure ? kIdPressure : kIdDualShock;
}

pad::PortState input(int port, u64 field) {
    return g_source ? g_source(port, field, g_source_user) : pad::PortState{};
}

/// data[32] of both layouts (padButtonStatus as libpad's padRead copies it): ok, mode id, btns
/// (active low), rjoy_h, rjoy_v, ljoy_h, ljoy_v, 12 pressure bytes, 12 unknown (0).
void fill_data(u8* d, const Port& p, const pad::PortState& in) {
    const u16 buttons = in.buttons;
    std::memset(d, 0, 32);
    d[0] = 0;
    d[1] = mode_id(p);
    const u16 active_low = static_cast<u16>(~buttons);
    d[2] = static_cast<u8>(active_low);
    d[3] = static_cast<u8>(active_low >> 8);
    if (p.analog) {  // DualShock / pressure mode: the sticks; digital mode reports them centred
        d[4] = in.rx;
        d[5] = in.ry;
        d[6] = in.lx;
        d[7] = in.ly;
    } else {
        for (int i = 4; i < 8; ++i) d[i] = pad::kAxisCentre;
    }
    if (p.analog && p.pressure) {  // pressure mode (0x79)
        // Pressure bytes (padButtonStatus order): right, left, up, down, triangle, circle, cross,
        // square, l1, r1, l2, r2; 0xFF when pressed, 0 released.
        static constexpr u16 kOrder[12] = {pad::kRight, pad::kLeft, pad::kUp,  pad::kDown,
                                           pad::kTriangle, pad::kCircle, pad::kCross, pad::kSquare,
                                           pad::kL1,  pad::kR1,  pad::kL2,  pad::kR2};
        for (int i = 0; i < 12; ++i) d[8 + i] = (buttons & kOrder[i]) ? 0xFF : 0x00;
    }
}

void put32(u8* b, u32 off, u32 v) { std::memcpy(b + off, &v, 4); }
void put16(u8* b, u32 off, u16 v) { std::memcpy(b + off, &v, 2); }

/// Writes the next half of `port`'s pad area (what padman DMAs once per VBLANK).
void write_area(Ctx* ctx, int index, u64 field) {
    Port& p = P().port[index];
    const bool dev = connected(index);
    const pad::PortState in = dev ? input(index, field) : pad::PortState{};
    ++p.frame;
    p.written_field = field;
    if (p.proto == Proto::Old) {
        u8 b[64] = {};
        put32(b, 0x00, p.frame);
        b[0x04] = dev ? kStateStable : kStateDisconn;
        b[0x05] = kReqComplete;
        b[0x06] = dev ? 1 : 0;  // ok
        if (dev)
            fill_data(b + 0x08, p, in);
        else
            std::memset(b + 0x08, 0xFF, 32);
        put32(b, 0x28, dev ? 32u : 0u);  // length
        b[0x2D] = dev ? 2 : 0;           // CTP: configurable pad
        b[0x2E] = dev ? kModelDualShock2 : 0;
        ee_write(ctx, p.area + (p.frame & 1u) * 64u, b, sizeof b);
    } else {
        u8 b[128] = {};
        if (dev)
            fill_data(b + 0x00, p, in);
        else
            std::memset(b + 0x00, 0xFF, 32);
        std::memset(b + 0x28, 0xFF, 8);  // actAlignData: no motor mapped
        if (dev) {
            put16(b, 0x50, kTypeDigital);
            put16(b, 0x52, kTypeDualShock);
        }
        put32(b, 0x58, p.frame);
        put32(b, 0x60, dev ? 32u : 0u);  // length
        b[0x64] = dev ? kModeConfigReady : kModeConfigNoPad;
        b[0x65] = dev ? mode_id(p) : 0;
        b[0x66] = dev ? kModelDualShock2 : 0;
        b[0x67] = dev ? 1 : 0;  // buttonDataReady
        b[0x68] = dev ? 2 : 0;  // nrOfModes
        b[0x69] = p.analog ? 1 : 0;  // modeCurOffs
        b[0x6A] = static_cast<u8>(dev ? kActuators : 0);
        b[0x6D] = p.analog ? 1 : 0;  // mode
        b[0x6E] = p.lock;  // lock: padSetMainMode's argument as stored (ee_pdata.lock = lock)
        b[0x70] = dev ? kStateStable : kStateDisconn;
        b[0x71] = kReqComplete;
        b[0x72] = kTaskUpdatePad;  // currentTask
        ee_write(ctx, p.area + (p.frame & 1u) * 128u, b, sizeof b);
    }
}

/// New protocol: the open-slot area (struct open_slot: frame, openSlots[2]).
void write_stat(Ctx* ctx) {
    PadState& s = P();
    if (!s.stat_area) return;
    ++s.stat_frame;
    u8 b[128] = {};
    put32(b, 0, s.stat_frame);
    for (int port = 0; port < kPorts; ++port) put32(b, 4 + 4 * static_cast<u32>(port), s.port[port].open ? 1u : 0u);
    ee_write(ctx, s.stat_area + (s.stat_frame & 1u) * 128u, b, sizeof b);
}

u64 field_now(const Ctx* ctx) { return clock::vblank_starts(ctx->cycles); }

// Reply words (ps2sdk padman rpcserver.c; libpad reads the same ones).
constexpr u32 kW3 = 12, kW4 = 16, kW5 = 20;

void reply(u32 buf, u32 byte_off, s32 value) { ram_write32(buf + byte_off, static_cast<u32>(value)); }

/// Port index of a command's (port, slot) arguments, or -1 (bad port, or a slot > 0: no
/// multitap, padGetSlotMax is 1).
int port_of(u32 buf) {
    const u32 port = ram_read32(buf + 4), slot = ram_read32(buf + 8);
    return (port < static_cast<u32>(kPorts) && slot == 0) ? static_cast<int>(port) : -1;
}

s32 info_mode(const Port& p, int port, s32 term, s32 index) {
    if (!connected(port)) return 0;
    switch (term) {
    case 1:  // PAD_MODECURID
        return mode_id(p) >> 4;
    case 2:  // PAD_MODECUREXID
        return p.analog ? kTypeDualShock : kTypeDigital;
    case 3:  // PAD_MODECUROFFS
        return p.analog ? 1 : 0;
    case 4:  // PAD_MODETABLE
        if (index == -1) return 2;
        if (index == 0) return kTypeDigital;
        if (index == 1) return kTypeDualShock;
        return 0;
    default:
        return -1;
    }
}

}  // namespace

// ------------------------------------------------------------------------ RPC handlers
u32 pad_call(Ctx* ctx, u32 fno, u32 buf, u32) {
    PadState& s = P();
    if (fno != 1) {
        log_once("padman RPC function (libpad only uses 1)", fno, "answered unchanged");
        return buf;
    }
    const u32 cmd = ram_read32(buf);
    const bool old = (cmd & 0x80000000u) != 0;
    const u32 op = old ? cmd - 0x80000100u + 1u : cmd;  // old 0x80000100 = OPEN = new 1, and so on
    const int port = port_of(buf);
    Port* p = port >= 0 ? &s.port[port] : nullptr;
    switch (op) {
    case 0x01: {  // OPEN {cmd, port, slot, ?, padArea} -> w3 result, w5 IOP padBuf
        if (!p) {
            reply(buf, kW3, 0);
            return buf;
        }
        p->open = true;
        p->proto = old ? Proto::Old : Proto::New;
        p->area = ram_read32(buf + 16);
        p->frame = 0;
        p->analog = p->pressure = false;  // a freshly found DualShock 2 is digital
        p->lock = 0;
        // Both halves at once: the pad is found and STABLE before the EE looks (Play! does the
        // same; real padman takes a few fields to reach STABLE).
        const u64 f = field_now(ctx);
        write_area(ctx, port, f);
        write_area(ctx, port, f);
        write_stat(ctx);
        reply(buf, kW3, 1);
        reply(buf, kW5, static_cast<s32>(kIopPadBuf + static_cast<u32>(port) * 0x100u));
        return buf;
    }
    case 0x03:  // INFO_ACT {cmd, port, slot, act, cmd} -> w5
        reply(buf, kW5,
              p && connected(port) && static_cast<s32>(ram_read32(buf + 12)) == -1 ? static_cast<s32>(kActuators) : 0);
        return buf;
    case 0x04:  // INFO_COMB -> w5
        reply(buf, kW5, 0);
        return buf;
    case 0x05:  // INFO_MODE {cmd, port, slot, term, index} -> w5 (old protocol only)
        reply(buf, kW5,
              p ? info_mode(*p, port, static_cast<s32>(ram_read32(buf + 12)), static_cast<s32>(ram_read32(buf + 16)))
                : 0);
        return buf;
    case 0x06: {  // SET_MMODE {cmd, port, slot, mode, lock} -> w5
        // padMiscFuncs.c padSetMainMode: 0 for a mode the pad does not have (mode >= numModes);
        // otherwise mode and lock are stored and TASK_SET_MAIN_MODE sends both to the pad, which
        // switches whatever the previous lock was (the lock only disables the pad's own ANALOG
        // button, which the input side has no notion of). The old protocol (rom0:PADMAN) is
        // answered like ps2sdk's padman-1300 build of the same source (DECISIONS #64). Not
        // modelled: the 0 answered while a previous task is still busy (commands finish within a
        // field here).
        if (!p || !connected(port)) {
            reply(buf, kW5, 0);
            return buf;
        }
        const u32 mode = ram_read32(buf + 12), lock = ram_read32(buf + 16);
        if (mode >= 2) {  // numModes of a DualShock 2: digital, DualShock
            reply(buf, kW5, 0);
            return buf;
        }
        p->analog = mode == 1;
        if (!p->analog) p->pressure = false;
        p->lock = static_cast<u8>(lock);
        reply(buf, kW5, 1);
        return buf;
    }
    case 0x07:  // SET_ACTDIR {cmd, port, slot, align[6]} -> w5 (motors are not modelled)
        log_once("padman SetActDirect", 0, "motor values accepted and ignored");
        reply(buf, kW5, p && connected(port) ? 1 : 0);
        return buf;
    case 0x08:  // SET_ACTALIGN -> w5
        reply(buf, kW5, p && connected(port) ? 1 : 0);
        return buf;
    case 0x09:  // GET_BTNMASK {cmd, port, slot} -> w3
        reply(buf, kW3, p && connected(port) ? static_cast<s32>(kButtonMaskDs2) : 0);
        return buf;
    case 0x0A:  // SET_BTNINFO {cmd, port, slot, info} -> w4 (pressure data shows in analog mode, 0x79)
        if (!p || !connected(port)) {
            reply(buf, kW4, 0);
            return buf;
        }
        p->pressure = ram_read32(buf + 12) != 0;
        reply(buf, kW4, 1);
        return buf;
    case 0x0B:  // SET_VREF -> w7
        reply(buf, 28, p && connected(port) ? 1 : 0);
        return buf;
    case 0x0C:  // GET_PORTMAX -> w3
        reply(buf, kW3, kPorts);
        return buf;
    case 0x0D:  // GET_SLOTMAX {cmd, port} -> w3
        reply(buf, kW3, ram_read32(buf + 4) < static_cast<u32>(kPorts) ? 1 : 0);
        return buf;
    case 0x0E:  // CLOSE {cmd, port, slot, ?, mode} -> w3
        if (p) p->open = false;
        write_stat(ctx);
        reply(buf, kW3, p ? 1 : 0);
        return buf;
    case 0x0F:  // END -> w3
        for (Port& q : s.port) q.open = false;
        s.stat_area = 0;
        reply(buf, kW3, 1);
        return buf;
    case 0x10:  // INIT {cmd, ?, ?, ?, statBuf} -> w3 (new protocol only)
        if (old) break;
        s.stat_area = ram_read32(buf + 16);
        s.stat_frame = 0;
        write_stat(ctx);
        write_stat(ctx);
        reply(buf, kW3, 1);
        return buf;
    case 0x12:  // GET_MODVER -> w3 (new protocol only)
        if (old) break;
        reply(buf, kW3, static_cast<s32>(kModVersion));
        return buf;
    default:
        break;
    }
    log_once("padman command (not modelled)", cmd, "answered unchanged");
    return buf;
}

u32 pad_call_aux(Ctx*, u32 fno, u32 buf, u32) {
    // libpad binds the second server but never calls it.
    log_once("padman second server function (not modelled)", fno, "answered unchanged");
    return buf;
}

// ----------------------------------------------------------------------- per-field work
void pad_sync(Ctx* ctx) {
    PadState& s = P();
    const u64 f = field_now(ctx);
    if (f == s.last_field) return;
    s.last_field = f;
    for (int port = 0; port < kPorts; ++port)
        if (s.port[port].open && s.port[port].written_field != f) write_area(ctx, port, f);
    write_stat(ctx);
}

void pad_reset() { P() = PadState{}; }

// ------------------------------------------------------------------------- input side
void pad::set_input_source(InputSource source, void* user) {
    g_source = source;
    g_source_user = user;
}

}  // namespace ps2::iop
