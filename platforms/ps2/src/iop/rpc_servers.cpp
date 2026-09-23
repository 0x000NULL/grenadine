// HLE IOP RPC servers (ps2/sif.h, DECISIONS.md #12). Function numbers and argument layouts:
// ps2sdk common/include/fileio-common.h (FIO_F_* and struct _fio_*_arg) and ee/kernel/src/
// fileio.c + iopheap.c (the EE clients: what each call sends and how many reply bytes it
// reads back). Read as references only; nothing copied.
#include <cstdio>
#include <string>

#include "iop_internal.h"
#include "ps2/mmio.h"
#include "ps2/sif.h"
#include "recomp/mem.h"

namespace ps2::iop {

namespace {

// Guest-visible errno values (newlib / ioman numbering).
constexpr s32 kENOENT = 2;
constexpr s32 kEIO = 5;
constexpr s32 kEBADF = 9;

// IOP RAM layout of the HLE servers (the IOP kernel/modules would sit below 0x10000).
constexpr u32 kServerDataBase = 0x00020000u;  // one fake SifRpcServerData_t per server, 0x100 apart
constexpr u32 kServerBufBase = 0x00030000u;   // one 64 KB receive buffer per server
constexpr u32 kServerBufSize = 0x10000u;
constexpr u32 kHeapBase = 0x00100000u;  // iopheap bump allocator
constexpr u32 kHeapEnd = 0x001F0000u;

struct ServerState {
    u32 heap_next = kHeapBase;
    s32 next_fd = 3;
};

ServerState& st() {
    static ServerState s;
    return s;
}

std::string read_iop_string(u32 addr, u32 max) {
    std::string s;
    for (u32 i = 0; i < max; ++i) {
        const char c = static_cast<char>(ram_read8(addr + i));
        if (c == 0) break;
        s.push_back(c);
    }
    return s;
}

/// Replies with one int at the start of the server's buffer.
u32 reply_int(u32 buf, s32 value) {
    ram_write32(buf, static_cast<u32>(value));
    return buf;
}

bool is_console_fd(s32 fd) { return fd == 1 || fd == 2; }

// ------------------------------------------------------------------ fileio 0x80000001
u32 fileio_call(Ctx* ctx, u32 fno, u32 buf, u32) {
    switch (fno) {
    case 0: {  // FIO_F_OPEN: {int mode; char name[256]}
        const std::string name = read_iop_string(buf + 4, 256);
        if (name.rfind("tty", 0) == 0) return reply_int(buf, st().next_fd++);
        log_once("fileio open (no filesystem at M1)", fno, name.c_str());
        return reply_int(buf, -kENOENT);
    }
    case 1:  // FIO_F_CLOSE: {int fd}
        return reply_int(buf, 0);
    case 3: {  // FIO_F_WRITE: {int fd; void *ptr; u32 size; u32 mis; u8 aligned[16]}
        const s32 fd = static_cast<s32>(ram_read32(buf));
        const u32 ptr = ram_read32(buf + 4);
        const u32 size = ram_read32(buf + 8);
        u32 mis = ram_read32(buf + 12);
        if (mis > 16 || mis > size) mis = size < 16 ? size : 16;
        if (!is_console_fd(fd) && fd < 3) {
            log_once("fileio write to unknown fd", static_cast<u32>(fd), "returns -EBADF");
            return reply_int(buf, -kEBADF);
        }
        std::string bytes;
        bytes.reserve(size);
        // The unaligned head travels inside the argument, the rest is pulled from EE memory
        // (the real server fetches it with SIF DMA).
        for (u32 i = 0; i < mis; ++i) bytes.push_back(static_cast<char>(ram_read8(buf + 16 + i)));
        for (u32 i = mis; i < size; ++i) bytes.push_back(static_cast<char>(recomp::rt::mem_read8(ctx, ptr + i)));
        mmio_console_write(bytes.data(), bytes.size());
        return reply_int(buf, static_cast<s32>(size));
    }
    case 4:  // FIO_F_LSEEK on a tty: position 0
        return reply_int(buf, 0);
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

constexpr Server kServers[] = {
    {sif::kServerFileio, "fileio", fileio_call, kServerDataBase + 0x000, kServerBufBase + 0 * kServerBufSize},
    {sif::kServerIopHeap, "iopheap", iopheap_call, kServerDataBase + 0x100, kServerBufBase + 1 * kServerBufSize},
};

}  // namespace

const Server* find_server(u32 sid) {
    for (const Server& s : kServers)
        if (s.sid == sid) return &s;
    return nullptr;
}

const Server* find_server_by_sd(u32 sd) {
    for (const Server& s : kServers)
        if (s.sd == sd) return &s;
    return nullptr;
}

void servers_reset() { st() = ServerState{}; }

}  // namespace ps2::iop
