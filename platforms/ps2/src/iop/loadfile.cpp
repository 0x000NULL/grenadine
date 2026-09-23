// HLE LOADFILE server 0x80000006 and the HLE module table (M3.3; PLAN.md "loadfile (rom0:/host:
// names -> HLE module table)").
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk ee/kernel/src/loadfile.c
// (the EE client: SifLoadFileInit binds 0x80000006; _SifLoadModule sends struct
// _lf_module_load_arg {int arg_len; int modres; char path[252]; char args[252]} and reads 8
// bytes back: {int result, int modres}), common/include/loadfile-common.h (LF_F_* function
// numbers and argument structs), iop/system/loadfile/src/loadfile.c (the IOP server: MOD_LOAD
// answers LoadStartModule's id or error in word 0 and the module's start result in word 1;
// GET_VERSION answers 0x30303133) and iop/system/modload (a module file that cannot be opened is
// KE_NOFILE, -203; iop/kernel/include/kerr.h).
//
// The HLE IOP runs no IRX code (Phase B, PLAN.md). "Loading" a module means: if its name is in
// the table below, it is resident at once (start result MODULE_RESIDENT_END = 0) and its RPC
// servers become bindable; the module file itself is never read, so it need not exist. Any other
// module - a rom0: module the HLE does not implement (MCMAN, LIBSD, ...), an IRX on host:/cdrom0:
// that is not in the table, rom0:FONTM-style data - fails exactly like a module file that is not
// there: result KE_NOFILE, logged once per path (the backlog). Rationale: every ps2sdk caller must
// already handle a failed load (modetest prints "sifLoadModule ... failed" and stops); claiming
// success for code that never runs would instead leave the caller binding a server that never
// appears, i.e. the RPC livelock stop (exit 248) with no hint of the cause.
#include <cctype>
#include <cstdio>
#include <set>
#include <string>

#include "iop_internal.h"
#include "ps2/sif.h"

namespace ps2::iop {

namespace {

// kerr.h
constexpr s32 kKeError = -1;
constexpr s32 kKeUnknownModule = -202;
constexpr s32 kKeNoFile = -203;

constexpr u32 kModuleResidentEnd = 0;
constexpr u32 kFirstModuleId = 0x20;  // ids of HLE-loaded modules count up from here
constexpr u32 kLoadfileVersion = 0x30303133u;

struct HleModule {
    const char* name;       // module name (IRX module-info name, lower case)
    const char* files[4];   // accepted file names: rom0 entries and IRX file names, upper case
    u32 servers[2];         // RPC servers it registers (0 = none)
};

// rom0:PADMAN speaks the old libpad protocol; XPADMAN and ps2sdk's padman.irx (freepad) the new
// one (ps2sdk iop/input/padman builds as XPADMAN by default). SIO2MAN only provides the SIO2
// driver the pad modules sit on.
constexpr HleModule kModules[] = {
    {"sio2man", {"SIO2MAN", "XSIO2MAN", "SIO2MAN.IRX", nullptr}, {0, 0}},
    {"padman", {"PADMAN", nullptr, nullptr, nullptr}, {sif::kServerPadOld1, sif::kServerPadOld2}},
    {"xpadman", {"XPADMAN", "PADMAN.IRX", "FREEPAD.IRX", "XPADMAN.IRX"}, {sif::kServerPadNew1, sif::kServerPadNew2}},
};
constexpr std::size_t kModuleCount = sizeof kModules / sizeof kModules[0];

struct LoadfileState {
    u32 id[kModuleCount] = {};  // 0 = not loaded
    u32 next_id = kFirstModuleId;
    std::set<std::string> logged;  // paths already reported (the backlog lists each once)
};

LoadfileState& L() {
    static LoadfileState s;
    return s;
}

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

/// File name part of a module path: after the device ("rom0:", "host:", "cdrom0:"), after the
/// last '/' or '\\', without an ISO9660 ";1" version; upper case.
std::string file_name(const std::string& path) {
    std::string s = path;
    const std::size_t colon = s.find(':');
    if (colon != std::string::npos) s = s.substr(colon + 1);
    const std::size_t slash = s.find_last_of("/\\");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    const std::size_t semi = s.find(';');
    if (semi != std::string::npos) s = s.substr(0, semi);
    return upper(s);
}

int find_module(const std::string& path) {
    const std::size_t colon = path.find(':');
    const std::string dev = colon == std::string::npos ? std::string() : upper(path.substr(0, colon + 1));
    const std::string name = file_name(path);
    for (std::size_t m = 0; m < kModuleCount; ++m) {
        for (const char* f : kModules[m].files) {
            if (!f || name != f) continue;
            // Bare names (no extension) are ROM entries: only rom0:/rom: may name them.
            const bool rom_entry = std::string(f).find('.') == std::string::npos;
            if (rom_entry && dev != "ROM0:" && dev != "ROM:") continue;
            return static_cast<int>(m);
        }
    }
    return -1;
}

/// MOD_LOAD / MG_MOD_LOAD: {int arg_len; int modres; char path[252]; char args[252]}.
u32 mod_load(u32 buf) {
    const std::string path = read_iop_string(buf + 8, 252);
    const int m = find_module(path);
    LoadfileState& s = L();
    if (m < 0) {
        if (s.logged.insert(path).second)
            std::fprintf(stderr, "iop: loadfile: \"%s\" is not an HLE module: load fails with KE_NOFILE (-203)\n",
                         path.c_str());
        ram_write32(buf, static_cast<u32>(kKeNoFile));
        ram_write32(buf + 4, 0);
        return buf;
    }
    if (!s.id[m]) {
        s.id[m] = s.next_id++;
        for (u32 sid : kModules[m].servers)
            if (sid) register_server(sid);
        if (s.logged.insert(path).second)
            std::fprintf(stderr, "iop: loadfile: \"%s\" -> HLE module %s, id %u\n", path.c_str(), kModules[m].name,
                         s.id[m]);
    }
    // A second load of a resident module answers the same id (the HLE keeps one instance).
    ram_write32(buf, s.id[m]);
    ram_write32(buf + 4, kModuleResidentEnd);
    return buf;
}

}  // namespace

u32 loadfile_call(Ctx*, u32 fno, u32 buf, u32) {
    switch (fno) {
    case 0:  // LF_F_MOD_LOAD
    case 4:  // LF_F_MG_MOD_LOAD (encrypted MagicGate module: same table, same answers)
        return mod_load(buf);
    case 2: {  // LF_F_SET_ADDR {u32 iop_addr; int type; u32 val} -> {int result}
        const u32 addr = ram_read32(buf), type = ram_read32(buf + 4), val = ram_read32(buf + 8);
        if (type == 0) {
            ram_write8(addr, static_cast<u8>(val));
        } else if (type == 1) {
            ram_write8(addr, static_cast<u8>(val));
            ram_write8(addr + 1, static_cast<u8>(val >> 8));
        } else {
            ram_write32(addr, val);
        }
        return reply_int(buf, 0);
    }
    case 3: {  // LF_F_GET_ADDR {u32 iop_addr; int type} -> {int result; int type; u32 val}
        const u32 addr = ram_read32(buf), type = ram_read32(buf + 4);
        u32 val = ram_read32(addr);
        if (type == 0) val &= 0xFFu;
        if (type == 1) val &= 0xFFFFu;
        ram_write32(buf + 8, val);
        return reply_int(buf, 0);
    }
    case 9: {  // LF_F_SEARCH_MOD_BY_NAME {int id; int dummy; char name[252]} -> {int id}
        const std::string name = read_iop_string(buf + 8, 252);
        for (std::size_t m = 0; m < kModuleCount; ++m)
            if (L().id[m] && upper(name) == upper(kModules[m].name)) return reply_int(buf, static_cast<s32>(L().id[m]));
        return reply_int(buf, kKeUnknownModule);
    }
    case 0xFF:  // LF_F_GET_VERSION
        return reply_int(buf, static_cast<s32>(kLoadfileVersion));
    default:
        // ELF_LOAD / MG_ELF_LOAD (an EE ELF loaded by the IOP: ExecPS2 territory, out of scope),
        // MOD_BUF_LOAD (IRX bytes in IOP memory: nothing can run them), MOD_STOP/UNLOAD,
        // SEARCH_MOD_BY_ADDRESS: not modelled, answer KE_ERROR.
        log_once("loadfile function (not modelled)", fno, "answers KE_ERROR (-1)");
        ram_write32(buf + 4, 0);
        return reply_int(buf, kKeError);
    }
}

void loadfile_reset() { L() = LoadfileState{}; }

}  // namespace ps2::iop
