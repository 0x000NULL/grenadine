// HLE MCSERV / XMCSERV: the memory card RPC server 0x80000400 that ps2sdk's libmc binds (M4.3,
// DECISIONS #58). The card itself is ps2/iop/memcard.h; this file only unpacks libmc's argument
// structs and writes back what the IOP server writes: the 4- or 12-byte rpc_stat reply and the
// data it DMAs into EE memory (read payload, end parameters, getdir tables, the current dir).
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk 3304cd8
// iop/memorycard/mcserv/src/mcserv.c (function numbers of both builds, what each one DMAs and
// answers, rpc_stat kept between calls: an unknown function leaves the last result in place,
// which is how libmc tells the protocols apart), ee/rpc/memorycard/src/libmc.c (the client: which
// numbers it sends, mcDescParam_t / mcNameParam_t layouts, the 4 / 12 reply bytes, the end
// functions that copy size1/size2 bytes) and common/include/libmc-common.h.
//
// Protocols. The old MCSERV (rom0:MCSERV, ps2sdk's mcserv-1300 / mcserv-old builds) answers only
// 0x70..0x80; XMCSERV (rom0:XMCSERV, ps2sdk's default mcserv.irx) answers those and 0x01..0x33 /
// 0xFE. Which one runs is decided by the module loadfile loaded (set_protocol). libmc's mcInit
// probes with FLUSH(-1) under both numberings, then INIT 0xFE: an old server leaves the FLUSH's
// -5 (sceMcResDeniedPermit) in rpc_stat, which sends libmc to the old protocol.
//
// Reads and the getinfo end parameters: the real server DMAs the 16/64-byte aligned middle of a
// read straight to the buffer and hands the unaligned head and tail to libmc's end function in
// mcEndParam(2)_t (size1/size2/dest1/dest2/src1/src2). Here every byte goes straight to the
// buffer and size1 = size2 = 0, so the end function copies nothing: the EE ends up with the same
// bytes (as the HLE fileio read does, DECISIONS #22).
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "iop_internal.h"
#include "ps2/iop/memcard.h"
#include "recomp/mem.h"

namespace ps2::iop {

namespace {

constexpr u32 kMcservVersion = 0x208;  // ps2sdk mcserv IRX_ID 2.8
constexpr u32 kMcmanVersion = 0x20B;   // ps2sdk mcman IRX_ID 2.11
constexpr u32 kStatOffset = 0x8000;    // rpc_stat lives here in the server's 64 KB buffer page
constexpr u32 kEndParamOld = 64;       // mcEndParam_t
constexpr u32 kEndParamNew = 192;      // mcEndParam2_t (formatted at +144)

struct McservState {
    bool x = true;  // XMCSERV numbering accepted
    s32 result = 0;
    u32 mcserv_version = 0;
    u32 mcman_version = 0;
};

McservState& M() {
    static McservState s;
    return s;
}

s32 r32(u32 a) { return static_cast<s32>(ram_read32(a)); }

void ee_zero(Ctx* ctx, u32 addr, u32 n) {
    const std::vector<u8> z(n, 0);
    ee_write(ctx, addr, z.data(), z.size());
}

// mcDescParam_t (48 bytes): fd 0, port 4, slot 8, size 12, offset 16, origin 20, buffer 24,
// param 28, data[16] 32.
// mcNameParam_t (1044 bytes): port 0, slot 4, flags 8, maxent 12, mcT / curdir 16, name[1024] 20.
std::string name_of(u32 buf) { return read_iop_string(buf + 20, 1024); }

s32 get_info(Ctx* ctx, u32 buf, bool x) {
    const int port = r32(buf + 4), slot = r32(buf + 8);
    const s32 size = r32(buf + 12), offset = r32(buf + 16), origin = r32(buf + 20);
    const u32 param = ram_read32(buf + 28);
    const s32 r = mc::detect(port, slot);
    u8 ep[kEndParamNew] = {};
    s32 type = 0, free = 0, formatted = 0;
    if (!x) {
        // _McGetInfo: type when asked (size), free when asked (offset) and the card answered.
        if (size > 0) type = mc::card_type(port, slot);
        if (r >= mc::kChangedCard && offset != 0) free = mc::free_clusters(port, slot);
    } else {
        // _McGetInfo2: type (origin), free (offset), formatted (size).
        if (origin > 0) type = mc::card_type(port, slot);
        if (r >= mc::kChangedCard) {
            if (offset > 0) free = mc::free_clusters(port, slot);
            if (size > 0) formatted = mc::formatted(port, slot) ? 1 : 0;
        }
    }
    for (int i = 0; i < 4; ++i) {
        ep[0 + i] = static_cast<u8>(static_cast<u32>(type) >> (8 * i));
        ep[4 + i] = static_cast<u8>(static_cast<u32>(free) >> (8 * i));
        ep[144 + i] = static_cast<u8>(static_cast<u32>(formatted) >> (8 * i));
    }
    ee_write(ctx, param, ep, x ? kEndParamNew : kEndParamOld);
    return r;
}

s32 read(Ctx* ctx, u32 buf, bool x) {
    const s32 fd = r32(buf);
    const s32 size = r32(buf + 12);
    const u32 dest = ram_read32(buf + 24), param = ram_read32(buf + 28);
    std::vector<u8> bytes;
    const s32 r = mc::read(fd, size > 0 ? static_cast<u32>(size) : 0u, &bytes);
    if (r > 0) ee_write(ctx, dest, bytes.data(), bytes.size());
    ee_zero(ctx, param, x ? kEndParamNew : kEndParamOld);  // size1 = size2 = 0: nothing for the end function
    return r;
}

s32 write(Ctx* ctx, u32 buf) {
    const s32 fd = r32(buf);
    s32 size = r32(buf + 12);
    s32 origin = r32(buf + 20);
    const u32 src = ram_read32(buf + 24);
    if (origin < 0) origin = 0;
    if (origin > 16) origin = 16;
    s32 written = 0;
    if (origin != 0) {
        // The unaligned head travels inside the argument (data[16]).
        u8 head[16];
        for (s32 i = 0; i < origin; ++i) head[i] = ram_read8(buf + 32 + static_cast<u32>(i));
        written = mc::write(fd, head, static_cast<u32>(origin));
        if (written != origin) return written;
    }
    if (size > 0) {
        // The rest is pulled from EE memory (sceSifGetOtherData).
        std::vector<u8> bytes(static_cast<std::size_t>(size));
        for (s32 i = 0; i < size; ++i) bytes[static_cast<std::size_t>(i)] = recomp::rt::mem_read8(ctx, src + static_cast<u32>(i));
        const s32 r = mc::write(fd, bytes.data(), static_cast<u32>(size));
        if (r != size) return r < 0 ? r : r + written;
        written += size;
    }
    return written;
}

s32 get_dir(Ctx* ctx, u32 buf) {
    const int port = r32(buf), slot = r32(buf + 4);
    u32 flags = ram_read32(buf + 8);
    const s32 maxent = r32(buf + 12);
    u32 table = ram_read32(buf + 16);
    const std::string name = name_of(buf);
    // mcserv asks mcman for one entry at a time and DMAs each to the next table slot; maxent <= 0
    // asks nothing at all (and answers 0 whatever the path).
    s32 count = 0;
    for (s32 left = maxent; left > 0; --left) {
        std::vector<mc::TblEntry> one;
        const s32 r = mc::get_dir(port, slot, name, flags & 0xFFFF, 1, &one);
        if (r < 0) return r;
        if (r == 0) break;
        u8 bytes[mc::kTblEntrySize];
        mc::tbl_to_bytes(one[0], bytes);
        ee_write(ctx, table, bytes, sizeof bytes);
        table += mc::kTblEntrySize;
        flags = 1;
        ++count;
    }
    return count;
}

s32 chdir(Ctx* ctx, u32 buf) {
    const int port = r32(buf), slot = r32(buf + 4);
    const u32 curdir = ram_read32(buf + 16);
    std::string cwd;
    const s32 r = mc::chdir(port, slot, name_of(buf), &cwd);
    if (r != mc::kSucceed) cwd = mc::current_dir(port);
    // The server DMAs its whole 1024-byte string buffer.
    std::vector<u8> bytes(1024, 0);
    std::memcpy(bytes.data(), cwd.data(), std::min<std::size_t>(cwd.size(), 1023));
    ee_write(ctx, curdir, bytes.data(), bytes.size());
    return r;
}

s32 set_info(Ctx* ctx, u32 buf) {
    const int port = r32(buf), slot = r32(buf + 4);
    const u32 flags = ram_read32(buf + 8);
    const u32 tbl = ram_read32(buf + 16);
    u8 bytes[mc::kTblEntrySize];
    for (u32 i = 0; i < mc::kTblEntrySize; ++i) bytes[i] = recomp::rt::mem_read8(ctx, tbl + i);
    return mc::set_file_info(port, slot, name_of(buf), mc::tbl_from_bytes(bytes), flags);
}

}  // namespace

void mcserv_set_protocol(bool x) { M().x = x; }

u32 mcserv_call(Ctx* ctx, u32 fno, u32 buf, u32) {
    McservState& s = M();
    const bool x = s.x;
    bool known = true;
    s32 r = 0;
    switch (fno) {
    case 0x70:
    case 0xFE:
        if (fno == 0xFE && !x) {
            known = false;
            break;
        }
        // _McInit: McRetOnly; the XMCSERV build also reports the module versions.
        r = mc::kSucceed;
        if (x) {
            s.mcserv_version = kMcservVersion;
            s.mcman_version = kMcmanVersion;
        }
        break;
    case 0x78:
        r = get_info(ctx, buf, false);
        break;
    case 0x01:
        if (!x) {
            known = false;
            break;
        }
        r = get_info(ctx, buf, true);
        break;
    case 0x71:
    case 0x02:
        if (fno == 0x02 && !x) {
            known = false;
            break;
        }
        r = mc::open(r32(buf), r32(buf + 4), name_of(buf), ram_read32(buf + 8));
        break;
    case 0x72:
    case 0x03:
        if (fno == 0x03 && !x) {
            known = false;
            break;
        }
        r = mc::close(r32(buf));
        break;
    case 0x73:
        r = read(ctx, buf, false);
        break;
    case 0x05:
        if (!x) {
            known = false;
            break;
        }
        r = read(ctx, buf, true);
        break;
    case 0x74:
    case 0x06:
        if (fno == 0x06 && !x) {
            known = false;
            break;
        }
        r = write(ctx, buf);
        break;
    case 0x75:
    case 0x04:
        if (fno == 0x04 && !x) {
            known = false;
            break;
        }
        r = mc::seek(r32(buf), r32(buf + 16), r32(buf + 20));
        break;
    case 0x76:
    case 0x0D:
        if (fno == 0x0D && !x) {
            known = false;
            break;
        }
        r = get_dir(ctx, buf);
        break;
    case 0x77:
    case 0x10:
        if (fno == 0x10 && !x) {
            known = false;
            break;
        }
        r = mc::format(r32(buf + 4), r32(buf + 8));
        break;
    case 0x79:
    case 0x0F:
        if (fno == 0x0F && !x) {
            known = false;
            break;
        }
        r = mc::remove(r32(buf), r32(buf + 4), name_of(buf), ram_read32(buf + 8));
        break;
    case 0x7A:
    case 0x0A:
        if (fno == 0x0A && !x) {
            known = false;
            break;
        }
        r = mc::flush(r32(buf));
        break;
    case 0x7B:
    case 0x0C:
        if (fno == 0x0C && !x) {
            known = false;
            break;
        }
        r = chdir(ctx, buf);
        break;
    case 0x7C:
    case 0x0E:
        if (fno == 0x0E && !x) {
            known = false;
            break;
        }
        r = set_info(ctx, buf);
        break;
    case 0x80:
    case 0x11:
        if (fno == 0x11 && !x) {
            known = false;
            break;
        }
        r = mc::unformat(r32(buf + 4), r32(buf + 8));
        break;
    case 0x12:
        if (!x) {
            known = false;
            break;
        }
        r = mc::get_ent_space(r32(buf), r32(buf + 4), name_of(buf));
        break;
    case 0x33:
        if (!x) {
            known = false;
            break;
        }
        // McCheckBlock: a folder has no blocks to check; every block is good.
        log_once("mcserv: CHECK_BLOCK (no blocks on a folder card)", fno, "answers 0");
        r = 0;
        break;
    case 0x7D:
    case 0x7E:
    case 0x7F:
        // Raw block erase / page read / page write: a folder card has no pages.
        log_once("mcserv: raw page / block access (no pages on a folder card)", fno, "answers -5 (sceMcResDeniedPermit)");
        r = mc::kDeniedPermit;
        break;
    default:
        known = false;
        break;
    }
    if (known) {
        s.result = r;
    } else {
        // The server does not set a result: rpc_stat keeps the last one (libmc's protocol probe).
        log_once("mcserv function (not served by this module)", fno, "rpc_stat keeps its last result");
    }
    const u32 stat = buf + kStatOffset;
    ram_write32(stat, static_cast<u32>(s.result));
    ram_write32(stat + 4, s.mcserv_version);
    ram_write32(stat + 8, s.mcman_version);
    return stat;
}

void mcserv_reset() {
    M() = McservState{};
    mc::reset();
}

}  // namespace ps2::iop
