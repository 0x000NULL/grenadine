// HLE IOP RPC servers (ps2/sif.h, DECISIONS.md #12). Function numbers and argument layouts:
// ps2sdk common/include/fileio-common.h (FIO_F_* and struct _fio_*_arg) and ee/kernel/src/
// fileio.c + iopheap.c (the EE clients: what each call sends and how many reply bytes it
// reads back), iop/fs/fileio/src/fileio.c (the IOP server: what it DMAs back per function).
// Read as references only; nothing copied. The ioman layer behind fileio is ps2/iop/fileio.h.
#include <cstdio>
#include <string>
#include <vector>

#include "iop_internal.h"
#include "ps2/iop/fileio.h"
#include "ps2/sif.h"
#include "recomp/mem.h"

namespace ps2::iop {

namespace {

// Guest-visible errno values (newlib / ioman numbering).
constexpr s32 kENOENT = fileio::kENOENT;
constexpr s32 kEIO = fileio::kEIO;

// IOP RAM layout of the HLE servers (the IOP kernel/modules would sit below 0x10000).
constexpr u32 kServerDataBase = 0x00020000u;  // one fake SifRpcServerData_t per server, 0x100 apart
constexpr u32 kServerBufBase = 0x00030000u;   // one 64 KB receive buffer per server
constexpr u32 kServerBufSize = 0x10000u;
constexpr u32 kHeapBase = 0x00100000u;  // iopheap bump allocator
constexpr u32 kHeapEnd = 0x001F0000u;

struct ServerState {
    u32 heap_next = kHeapBase;
};

ServerState& st() {
    static ServerState s;
    return s;
}

// ------------------------------------------------------------------ fileio 0x80000001
// Argument layouts: fileio-common.h (struct _fio_*_arg); reply = one int (the EE client reads 4
// bytes back). The file operations themselves are ps2/iop/fileio.h.
u32 fileio_call(Ctx* ctx, u32 fno, u32 buf, u32) {
    switch (fno) {
    case 0:  // FIO_F_OPEN: {int mode; char name[256]}
        return reply_int(buf, fileio::open(read_iop_string(buf + 4, 256), ram_read32(buf)));
    case 1:  // FIO_F_CLOSE: {int fd}
        return reply_int(buf, fileio::close(static_cast<s32>(ram_read32(buf))));
    case 2: {  // FIO_F_READ: {int fd; void *ptr; int size; struct _fio_read_data *read_data}
        const s32 fd = static_cast<s32>(ram_read32(buf));
        const u32 ptr = ram_read32(buf + 4);
        const s32 size = static_cast<s32>(ram_read32(buf + 8));
        const u32 read_data = ram_read32(buf + 12);
        std::vector<u8> bytes;
        const s32 r = fileio::read(fd, size > 0 ? static_cast<u32>(size) : 0u, &bytes);
        // The real server DMAs the aligned middle straight to `ptr` and the unaligned head/tail
        // into _fio_read_data for the EE end function (_fio_read_intr) to copy. Writing all of it
        // to `ptr` and reporting empty head/tail (size1 = size2 = 0) gives the EE the same bytes.
        ee_write(ctx, ptr, bytes.data(), bytes.size());
        u8 rd[48] = {};
        const u32 dest1 = ptr;
        for (int i = 0; i < 4; ++i) rd[8 + i] = static_cast<u8>(dest1 >> (8 * i));
        if (read_data) ee_write(ctx, read_data, rd, sizeof rd);
        return reply_int(buf, r);
    }
    case 3: {  // FIO_F_WRITE: {int fd; void *ptr; u32 size; u32 mis; u8 aligned[16]}
        const s32 fd = static_cast<s32>(ram_read32(buf));
        const u32 ptr = ram_read32(buf + 4);
        const u32 size = ram_read32(buf + 8);
        u32 mis = ram_read32(buf + 12);
        if (mis > 16 || mis > size) mis = size < 16 ? size : 16;
        if (size > 0x7FFFFFFFu) return reply_int(buf, -fileio::kEINVAL);
        std::vector<u8> bytes;
        bytes.reserve(size);
        // The unaligned head travels inside the argument, the rest is pulled from EE memory
        // (the real server fetches it with sceSifGetOtherData).
        for (u32 i = 0; i < mis; ++i) bytes.push_back(ram_read8(buf + 16 + i));
        for (u32 i = mis; i < size; ++i) bytes.push_back(recomp::rt::mem_read8(ctx, ptr + i));
        const s32 r = fileio::write(fd, bytes.data(), size);
        if (r == -fileio::kEBADF)
            log_once("fileio write to an fd that is not open for writing", static_cast<u32>(fd), "returns -EBADF");
        return reply_int(buf, r);
    }
    case 4:  // FIO_F_LSEEK: {int fd; int offset; int whence}
        return reply_int(buf, fileio::lseek(static_cast<s32>(ram_read32(buf)), static_cast<s32>(ram_read32(buf + 4)),
                                            static_cast<s32>(ram_read32(buf + 8))));
    case 6:  // FIO_F_REMOVE: {char path[256]}
        return reply_int(buf, fileio::remove(read_iop_string(buf, 256)));
    case 7:  // FIO_F_MKDIR: {char path[256]}
        return reply_int(buf, fileio::mkdir(read_iop_string(buf, 256)));
    case 8:  // FIO_F_RMDIR: {char path[256]}
        return reply_int(buf, fileio::rmdir(read_iop_string(buf, 256)));
    case 9:  // FIO_F_DOPEN: {char name[256]}
        return reply_int(buf, fileio::dopen(read_iop_string(buf, 256)));
    case 10:  // FIO_F_DCLOSE: {int fd}
        return reply_int(buf, fileio::dclose(static_cast<s32>(ram_read32(buf))));
    case 11: {  // FIO_F_DREAD: {int fd; io_dirent_t *buf} -> 300 bytes DMAed to buf on success
        const s32 fd = static_cast<s32>(ram_read32(buf));
        const u32 dest = ram_read32(buf + 4);
        fileio::IoStat stat;
        std::string name;
        const s32 r = fileio::dread(fd, &stat, &name);
        if (r > 0) {
            u8 d[fileio::kIoDirentSize];
            fileio::dirent_to_bytes(stat, name, d);
            ee_write(ctx, dest, d, sizeof d);
        }
        return reply_int(buf, r);
    }
    case 12: {  // FIO_F_GETSTAT: {io_stat_t *buf; char name[256]} -> 40 bytes DMAed on success
        const u32 dest = ram_read32(buf);
        fileio::IoStat stat;
        const s32 r = fileio::getstat(read_iop_string(buf + 4, 256), &stat);
        if (r >= 0) {
            u8 d[fileio::kIoStatSize];
            fileio::stat_to_bytes(stat, d);
            ee_write(ctx, dest, d, sizeof d);
        }
        return reply_int(buf, r);
    }
    case 13: {  // FIO_F_CHSTAT: {int cbit; io_stat_t stat; char name[256]}
        fileio::IoStat st;
        st.mode = ram_read32(buf + 4);
        st.attr = ram_read32(buf + 8);
        st.size = ram_read32(buf + 12);
        for (u32 i = 0; i < 8; ++i) {
            st.ctime[i] = ram_read8(buf + 16 + i);
            st.atime[i] = ram_read8(buf + 24 + i);
            st.mtime[i] = ram_read8(buf + 32 + i);
        }
        st.hisize = ram_read32(buf + 40);
        const std::string name = read_iop_string(buf + 4 + fileio::kIoStatSize, 256);
        if (name.rfind("host", 0) == 0)
            log_once("fileio chstat", fno, "host: accepted when the path exists; modes and times are fixed, nothing changes");
        return reply_int(buf, fileio::chstat(name, ram_read32(buf), st));
    }
    default:
        log_once("fileio function (not modelled)", fno, "returns -EIO");
        return reply_int(buf, -kEIO);
    }
}

// ----------------------------------------------------------------- iopheap 0x80000003
u32 iopheap_call(Ctx*, u32 fno, u32 buf, u32) {
    switch (fno) {
    case 1: {  // SifAllocIopHeap: {int size} -> {u32 addr}
        const u32 size = (ram_read32(buf) + 255u) & ~255u;  // SYSMEM allocates in 256-byte units
        ServerState& s = st();
        u32 addr = 0;
        if (size != 0 && s.heap_next + size <= kHeapEnd) {
            addr = s.heap_next;
            s.heap_next += size;
        }
        return reply_int(buf, static_cast<s32>(addr));
    }
    case 2:  // SifFreeIopHeap: {void *addr} -> {int result}; the bump allocator never reuses
        return reply_int(buf, 0);
    case 3: {  // SifLoadIopHeap: {void *addr; char path[256]} -> {int result}
        const std::string path = read_iop_string(buf + 4, 256);
        log_once("iopheap load (no ROM / host files)", fno, path.c_str());
        return reply_int(buf, -kENOENT);
    }
    default:
        log_once("iopheap function (not modelled)", fno, "returns -EIO");
        return reply_int(buf, -kEIO);
    }
}

constexpr Server server(u32 index, u32 sid, const char* name, ServerCall call) {
    return {sid, name, call, kServerDataBase + index * 0x100u, kServerBufBase + index * kServerBufSize};
}

// Every HLE server. `kBoot` of them run on a booted IOP (the rest belong to modules that
// loadfile "loads", loadfile.cpp). The receive buffers must stay below kHeapBase.
constexpr Server kServers[] = {
    server(0, sif::kServerFileio, "fileio", fileio_call),
    server(1, sif::kServerIopHeap, "iopheap", iopheap_call),
    server(2, sif::kServerLoadfile, "loadfile", loadfile_call),
    server(3, sif::kServerCdvdScmd, "cdvdfsv S-command", cdvd_scmd_call),
    server(4, sif::kServerPadOld1, "padman (rom0:PADMAN) 1", pad_call),
    server(5, sif::kServerPadOld2, "padman (rom0:PADMAN) 2", pad_call_aux),
    server(6, sif::kServerPadNew1, "padman (XPADMAN) 1", pad_call),
    server(7, sif::kServerPadNew2, "padman (XPADMAN) 2", pad_call_aux),
    server(8, sif::kServerAudsrv, "audsrv", audsrv_call),
    server(9, sif::kServerMcserv, "mcserv", mcserv_call),
};
constexpr std::size_t kServerCount = sizeof kServers / sizeof kServers[0];
constexpr std::size_t kBoot = 4;
static_assert(kServerBufBase + kServerCount * kServerBufSize <= kHeapBase, "server buffers overlap the IOP heap");

bool g_registered[kServerCount] = {};
bool g_registered_init = false;

bool registered(std::size_t i) {
    if (!g_registered_init) {
        for (std::size_t k = 0; k < kServerCount; ++k) g_registered[k] = k < kBoot;
        g_registered_init = true;
    }
    return g_registered[i];
}

}  // namespace

std::string read_iop_string(u32 addr, u32 max) {
    std::string s;
    for (u32 i = 0; i < max; ++i) {
        const char c = static_cast<char>(ram_read8(addr + i));
        if (c == 0) break;
        s.push_back(c);
    }
    return s;
}

u32 reply_int(u32 buf, s32 value) {
    ram_write32(buf, static_cast<u32>(value));
    return buf;
}

/// What a real server sends with SIF DMA straight into EE memory (dread's io_dirent_t,
/// getstat's io_stat_t, read's payload and its _fio_read_data, padman's pad areas).
void ee_write(Ctx* ctx, u32 addr, const u8* bytes, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) recomp::rt::mem_write8(ctx, addr + static_cast<u32>(i), bytes[i]);
}

const Server* find_server(u32 sid) {
    for (std::size_t i = 0; i < kServerCount; ++i)
        if (kServers[i].sid == sid) return registered(i) ? &kServers[i] : nullptr;
    return nullptr;
}

const Server* find_server_by_sd(u32 sd) {
    for (std::size_t i = 0; i < kServerCount; ++i)
        if (kServers[i].sd == sd) return registered(i) ? &kServers[i] : nullptr;
    return nullptr;
}

const char* server_name(u32 sid) {
    for (const Server& s : kServers)
        if (s.sid == sid) return s.name;
    return nullptr;
}

bool register_server(u32 sid) {
    for (std::size_t i = 0; i < kServerCount; ++i) {
        if (kServers[i].sid != sid) continue;
        (void)registered(i);
        g_registered[i] = true;
        return true;
    }
    return false;
}

void servers_reset() {
    st() = ServerState{};
    g_registered_init = false;
    fileio::reset();
    loadfile_reset();
    pad_reset();
    audsrv_reset();
    mcserv_reset();
}

}  // namespace ps2::iop
