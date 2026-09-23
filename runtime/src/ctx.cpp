#include "recomp/ctx.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <unordered_set>

#include "recomp/mem.h"

namespace recomp::rt {

namespace {
// RAM/SPR are allocated as arrays of u128 so `new[]`/`delete[]` use the over-aligned operators
// and the buffers are 16-byte aligned without any platform-specific allocator.
u8* alloc_zeroed(u32 bytes) {
    u128* q = new (std::nothrow) u128[bytes / sizeof(u128)]();
    return reinterpret_cast<u8*>(q);
}
void free_block(u8* p) { delete[] reinterpret_cast<u128*>(p); }
}  // namespace

Ctx* ctx_create() {
    Ctx* ctx = new (std::nothrow) Ctx{};
    if (!ctx) return nullptr;
    ctx->ram = alloc_zeroed(kRamSize);
    ctx->spr = alloc_zeroed(kSprSize);
    if (!ctx->ram || !ctx->spr) {
        ctx_destroy(ctx);
        return nullptr;
    }
    ctx_reset(ctx, 0);
    return ctx;
}

void ctx_destroy(Ctx* ctx) {
    if (!ctx) return;
    free_block(ctx->ram);
    free_block(ctx->spr);
    delete ctx;
}

void ctx_reset(Ctx* ctx, u32 entry_pc) {
    u8* ram = ctx->ram;
    u8* spr = ctx->spr;
    Trace* trace = ctx->trace;
    std::memset(static_cast<void*>(ctx), 0, sizeof(*ctx));
    ctx->ram = ram;
    ctx->spr = spr;
    ctx->trace = trace;
    if (ram) std::memset(ram, 0, kRamSize);
    if (spr) std::memset(spr, 0, kSprSize);
    ctx->pc = entry_pc;
}

void mem_log_unmapped(u32 addr, bool write) {
    static std::unordered_set<u64> seen;
    const u64 key = (static_cast<u64>(write) << 32) | addr;
    if (!seen.insert(key).second) return;
    std::fprintf(stderr, "recomp: unmapped %s at 0x%08x\n", write ? "write" : "read", addr);
}

}  // namespace recomp::rt
