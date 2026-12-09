// HLE LOADFILE server 0x80000006 and the HLE module table (M3.3; the design plan "loadfile (rom0:/host:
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
// The HLE IOP runs no IRX code (Phase B, the design plan). "Loading" a module means: if its name is in
// the table below, it is resident at once (start result MODULE_RESIDENT_END = 0) and its RPC
// servers become bindable; the module file itself is never read, so it need not exist. Any other
// module - a rom0: module the HLE does not implement, an IRX on host:/cdrom0:
// that is not in the table, rom0:FONTM-style data - fails exactly like a module file that is not
// there: result KE_NOFILE, logged once per path (the backlog). Rationale: every ps2sdk caller must
// already handle a failed load (modetest prints "sifLoadModule ... failed" and stops); claiming
// success for code that never runs would instead leave the caller binding a server that never
// appears, i.e. the RPC livelock stop (exit 248) with no hint of the cause.
//
// MOD_BUF_LOAD (SifExecModuleBuffer / SifLoadModuleBuffer: an IRX the EE copied into IOP memory,
// typically embedded in the ELF with bin2c; M4.2) recognizes the module by the name in its
// module info (IRX_ID): the IRX's PT 0x70000080 (.iopmod) program header gives the module-info
// address, whose first word points at the name, both relative to the LOAD segment
// (ps2sdk common/include/irx.h, iop/kernel/include/loadcore.h). A buffer that is not an IRX, or
// whose module is not in the table, answers KE_ERROR and is logged once per name.
//
// LIBSD / ps2sdk's freesd (libsd.irx) is an HLE module with no server (M4.2): audsrv needs it
// loaded, and the HLE audsrv drives no SPU2 registers, so nothing else is needed.
#include <cctype>
#include <cstdio>
#include <set>
#include <string>

#include "iop_internal.h"
#include "ps2/iop/memcard.h"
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
    const char* files[10];   // accepted file names: rom0 entries and IRX file names, upper case
    u32 servers[2];         // RPC servers it registers (0 = none)
    const char* irx[2];     // IRX module-info names accepted from a buffer (MOD_BUF_LOAD)
};

// rom0:PADMAN speaks the old libpad protocol; XPADMAN and ps2sdk's padman.irx (freepad) the new
// one (ps2sdk iop/input/padman builds as XPADMAN by default). SIO2MAN only provides the SIO2
// driver the pad modules sit on.
// File names: the IOP_BIN and IOP_BIN_ALTNAMES of ps2sdk 3304cd8's Makefiles (iop/sio/sio2man,
// sio2man-nano; iop/input/padman, padman-1300 = the old protocol, padman-2000; iop/memorycard/
// mcman, mcman-1300, mcman-2000; mcserv, mcserv-1300). Module-info names from a buffer
// (DECISIONS #64): every build of a module shares one IRX_ID name - sio2man.c "sio2man" (the
// SIO2LOG build "sio2man_logger"), freepad.c "padman", mcman "mcman_cex", mcserv "mcserv" - so
// an embedded padman / mcserv is taken for the default build (XPADMAN / XMCSERV protocol);
// libpad and libmc find the protocol by binding, so either kind of EE library works with it.
// libsd: rom0:LIBSD and ps2sdk's libsd.irx (freesd, module name "freesd"). audsrv: ps2sdk's
// audsrv.irx (module name "audsrv"), server 0x0870884E (audsrv.cpp).
constexpr HleModule kModules[] = {
    {"sio2man",
     {"SIO2MAN", "XSIO2MAN", "SIO2MAN.IRX", "FREESIO2.IRX", "RSIO2MAN.IRX", "SIO2MAN-OLD.IRX", "SIO2MAN-1300.IRX",
      "SIO2MAN-1400.IRX", "SIO2MAN-2000.IRX", "SIO2MAN-NANO.IRX"},
     {0, 0},
     {"sio2man", "sio2man_logger"}},
    {"padman",
     {"PADMAN", "PADMAN-1300.IRX", "PADMAN-OLD.IRX", nullptr},
     {sif::kServerPadOld1, sif::kServerPadOld2},
     {nullptr, nullptr}},
    {"xpadman",
     {"XPADMAN", "PADMAN.IRX", "FREEPAD.IRX", "XPADMAN.IRX", "PADMAN-1400.IRX", "PADMAN-2000.IRX", "RPADMAN.IRX"},
     {sif::kServerPadNew1, sif::kServerPadNew2},
     {"padman", nullptr}},
    {"libsd", {"LIBSD", "LIBSD.IRX", "FREESD.IRX", nullptr}, {0, 0}, {"freesd", "libsd"}},
    {"audsrv", {"AUDSRV.IRX", nullptr, nullptr, nullptr}, {sif::kServerAudsrv, 0}, {"audsrv", nullptr}},
    // Memory card (M4.3, ps2/iop/memcard.h): mcman provides the `mc` ioman device, mcserv the
    // libmc server 0x80000400. rom0:MCSERV and ps2sdk's mcserv-1300 / mcserv-old builds speak the
    // old protocol only; rom0:XMCSERV and ps2sdk's default mcserv.irx (and its -1400 / -2000
    // names) the XMCSERV one. An embedded mcserv IRX ("mcserv") is taken for the default build.
    {"mcman",
     {"MCMAN", "XMCMAN", "MCMAN.IRX", "MCMAN-OLD.IRX", "MCMAN-1300.IRX", "MCMAN-1400.IRX", "MCMAN-2000.IRX"},
     {0, 0},
     {"mcman_cex", "mcman"}},
    {"mcserv", {"MCSERV", "MCSERV-OLD.IRX", "MCSERV-1300.IRX", nullptr}, {sif::kServerMcserv, 0}, {nullptr, nullptr}},
    {"xmcserv",
     {"XMCSERV", "MCSERV.IRX", "MCSERV-1400.IRX", "MCSERV-2000.IRX"},
     {sif::kServerMcserv, 0},
     {"mcserv", nullptr}},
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

/// Makes module `m` resident (once) and answers {id, MODULE_RESIDENT_END} at `buf`. `what` names
/// the source in the log line (the quoted path, or the IRX buffer's module name).
u32 make_resident(u32 buf, int m, const std::string& what) {
    LoadfileState& s = L();
    if (!s.id[m]) {
        s.id[m] = s.next_id++;
        const std::string mod = kModules[m].name;
        if (mod == "mcman") mc::set_device_loaded(true);
        if (mod == "mcserv" || mod == "xmcserv") mcserv_set_protocol(mod == "xmcserv");
        for (u32 sid : kModules[m].servers)
            if (sid) register_server(sid);
        if (s.logged.insert(what).second)
            std::fprintf(stderr, "iop: loadfile: %s -> HLE module %s, id %u\n", what.c_str(), kModules[m].name,
                         s.id[m]);
    }
    // A second load of a resident module answers the same id (the HLE keeps one instance).
    ram_write32(buf, s.id[m]);
    ram_write32(buf + 4, kModuleResidentEnd);
    return buf;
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
    return make_resident(buf, m, "\"" + path + "\"");
}

}  // namespace

std::string irx_module_name(u32 addr) {
    // ELF32 header: e_ident "\x7fELF", e_phoff at 28, e_phentsize at 42, e_phnum at 44.
    if (ram_read32(addr) != 0x464C457Fu) return {};
    const u32 phoff = ram_read32(addr + 28);
    const u32 phentsize = ram_read32(addr + 42) & 0xFFFFu;
    const u32 phnum = ram_read32(addr + 44) & 0xFFFFu;
    if (phentsize < 32 || phnum == 0 || phnum > 16) return {};
    u32 iopmod = 0, load = 0;
    bool have_iopmod = false, have_load = false;
    for (u32 i = 0; i < phnum; ++i) {
        const u32 ph = addr + phoff + i * phentsize;
        const u32 type = ram_read32(ph);
        if (type == 0x70000080u && !have_iopmod) {
            iopmod = ram_read32(ph + 4);  // p_offset
            have_iopmod = true;
        } else if (type == 1u && !have_load) {
            load = ram_read32(ph + 4);
            have_load = true;
        }
    }
    if (!have_iopmod || !have_load) return {};
    const u32 module_info = ram_read32(addr + iopmod);  // IOPMOD moduleinfo: vaddr of the IRX_ID
    if (module_info == 0xFFFFFFFFu) return {};
    const u32 name_vaddr = ram_read32(addr + load + module_info);
    return read_iop_string(addr + load + name_vaddr, 64);
}

namespace {

/// MOD_BUF_LOAD: {void *ptr; int arg_len; char unused[252]; char args[252]} -> {result, modres}.
u32 mod_buf_load(u32 buf) {
    const u32 ptr = ram_read32(buf);
    const std::string name = irx_module_name(ptr);
    LoadfileState& s = L();
    for (std::size_t m = 0; m < kModuleCount; ++m)
        for (const char* n : kModules[m].irx)
            if (n && !name.empty() && name == n) return make_resident(buf, static_cast<int>(m), "IRX buffer \"" + name + "\"");
    const std::string what = name.empty() ? std::string("IRX buffer that is not an IRX") : "IRX buffer \"" + name + "\"";
    if (s.logged.insert(what).second)
        std::fprintf(stderr, "iop: loadfile: %s is not an HLE module: load fails with KE_ERROR (-1)\n", what.c_str());
    ram_write32(buf, static_cast<u32>(kKeError));
    ram_write32(buf + 4, 0);
    return buf;
}

}  // namespace

u32 loadfile_call(Ctx*, u32 fno, u32 buf, u32) {
    switch (fno) {
    case 0:  // LF_F_MOD_LOAD
    case 4:  // LF_F_MG_MOD_LOAD (encrypted MagicGate module: same table, same answers)
        return mod_load(buf);
    case 6:  // LF_F_MOD_BUF_LOAD
        return mod_buf_load(buf);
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
        // The table's name or an IRX module-info name of the row (an embedded padman is "padman").
        for (std::size_t m = 0; m < kModuleCount; ++m) {
            if (!L().id[m]) continue;
            bool hit = upper(name) == upper(kModules[m].name);
            for (const char* n : kModules[m].irx) hit = hit || (n && upper(name) == upper(n));
            if (hit) return reply_int(buf, static_cast<s32>(L().id[m]));
        }
        return reply_int(buf, kKeUnknownModule);
    }
    case 0xFF:  // LF_F_GET_VERSION
        return reply_int(buf, static_cast<s32>(kLoadfileVersion));
    default:
        // ELF_LOAD / MG_ELF_LOAD (an EE ELF loaded by the IOP: ExecPS2 territory, out of scope),
        // MOD_STOP/UNLOAD, SEARCH_MOD_BY_ADDRESS: not modelled, answer KE_ERROR.
        log_once("loadfile function (not modelled)", fno, "answers KE_ERROR (-1)");
        ram_write32(buf + 4, 0);
        return reply_int(buf, kKeError);
    }
}

void loadfile_reset() { L() = LoadfileState{}; }

}  // namespace ps2::iop
