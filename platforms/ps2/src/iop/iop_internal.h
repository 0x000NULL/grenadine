// Shared between the SIF transport (sif.cpp) and the HLE RPC servers (rpc_servers.cpp).
// Not part of any public interface.
#pragma once
#include <cstddef>
#include <string>

#include "common/types.h"
#include "recomp/ctx.h"

namespace ps2::iop {

using recomp::rt::Ctx;

// IOP RAM accessors (addresses masked to the 2 MB IOP RAM).
u8* ram_data();
u32 ram_read32(u32 addr);
void ram_write32(u32 addr, u32 value);
u8 ram_read8(u32 addr);
void ram_write8(u32 addr, u8 value);

/// Logs `what` to stderr once per distinct (category, key) pair: "the log is the backlog".
void log_once(const char* category, u32 key, const char* what);
/// Forgets which lines were logged (sif::reset).
void log_clear();

/// An RPC server implemented in C++. `call` receives the function number and the IOP address
/// and size of the data the client sent (already in IOP RAM at `buf`) and returns the IOP
/// address of the reply (0 = no reply data), or kReplyDeferred when the server thread blocks:
/// the client then waits until rpc_complete sends the end packet. It may read/write EE memory
/// through `ctx`.
using ServerCall = u32 (*)(Ctx* ctx, u32 fno, u32 buf, u32 size);

struct Server {
    u32 sid;
    const char* name;
    ServerCall call;
    u32 sd;   // IOP address of its (fake) SifRpcServerData_t, what BIND hands the client
    u32 buf;  // IOP address of its receive buffer (client send data lands here)
};

/// The HLE server table. find_* return nullptr for unknown ids / addresses and for servers whose
/// module is not loaded yet (register_server).
const Server* find_server(u32 sid);
const Server* find_server_by_sd(u32 sd);
/// Name of a server in the table whether or not its module is loaded; nullptr if unknown.
const char* server_name(u32 sid);
/// Makes a server of the table bindable (an HLE module was "loaded", loadfile.cpp). Servers of
/// the modules a booted IOP already runs (fileio, iopheap, loadfile, cdvdfsv) start registered.
/// Returns false if `sid` is not in the table.
bool register_server(u32 sid);
/// Forgets per-server state (open fds, IOP heap, loaded modules, open pads) and registrations.
void servers_reset();

inline constexpr u32 kReplyDeferred = 0xFFFFFFFFu;
/// Ends the deferred call of server `sid` with `reply` (as `call` would have returned it).
/// False if that server has no deferred call.
bool rpc_complete(Ctx* ctx, u32 sid, u32 reply);
/// isceSifSendCmd from the IOP: queues `packet` (header included, `size` bytes) to the EE.
void send_cmd_to_ee(Ctx* ctx, u32 cid, const u8* packet, u32 size);
/// An RPC_END packet from the EE (the EE answering a BIND/CALL the IOP sent to an EE server).
void ee_rpc_end(Ctx* ctx, const u8* packet);

/// Replies with one int at the start of the server's buffer; returns `buf`.
u32 reply_int(u32 buf, s32 value);
/// Reads a NUL-terminated string of at most `max` bytes from IOP RAM.
std::string read_iop_string(u32 addr, u32 max);
/// Writes `n` bytes to EE memory, as the IOP's SIF DMA does.
void ee_write(Ctx* ctx, u32 addr, const u8* bytes, std::size_t n);

// Servers implemented in their own files (function numbers and layouts in each file).
u32 loadfile_call(Ctx* ctx, u32 fno, u32 buf, u32 size);  // loadfile.cpp, 0x80000006
u32 cdvd_scmd_call(Ctx* ctx, u32 fno, u32 buf, u32 size); // cdvd.cpp, 0x80000593
u32 pad_call(Ctx* ctx, u32 fno, u32 buf, u32 size);       // padman.cpp, 0x8000010F / 0x80000100
u32 pad_call_aux(Ctx* ctx, u32 fno, u32 buf, u32 size);   // padman.cpp, 0x8000011F / 0x80000101
u32 audsrv_call(Ctx* ctx, u32 fno, u32 buf, u32 size);    // audsrv.cpp, 0x0870884E
u32 mcserv_call(Ctx* ctx, u32 fno, u32 buf, u32 size);    // mcserv.cpp, 0x80000400
/// The memory card server's protocol: true = XMCSERV (both numberings), false = old MCSERV.
void mcserv_set_protocol(bool x);
/// The module-info name of the IRX at IOP address `addr` ("" if it is not an IRX; loadfile.cpp).
std::string irx_module_name(u32 addr);
void loadfile_reset();
void pad_reset();
void audsrv_reset();
void mcserv_reset();
/// audsrv's per-period work up to ctx->cycles (audsrv.cpp); next period cycle or kNever.
void audsrv_sync(Ctx* ctx);
u64 audsrv_next_event(bool wake_only);
/// padman's per-field work: DMAs the state of every open pad into its EE area (padman.cpp).
void pad_sync(Ctx* ctx);

}  // namespace ps2::iop
