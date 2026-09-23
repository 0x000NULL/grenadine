// Shared between the SIF transport (sif.cpp) and the HLE RPC servers (rpc_servers.cpp).
// Not part of any public interface.
#pragma once
#include <cstddef>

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
/// address of the reply (0 = no reply data). It may read/write EE memory through `ctx`.
using ServerCall = u32 (*)(Ctx* ctx, u32 fno, u32 buf, u32 size);

struct Server {
    u32 sid;
    const char* name;
    ServerCall call;
    u32 sd;   // IOP address of its (fake) SifRpcServerData_t, what BIND hands the client
    u32 buf;  // IOP address of its receive buffer (client send data lands here)
};

/// The HLE server table. find_* return nullptr for unknown ids / addresses.
const Server* find_server(u32 sid);
const Server* find_server_by_sd(u32 sd);
/// Forgets per-server state (open fds, IOP heap).
void servers_reset();

}  // namespace ps2::iop
