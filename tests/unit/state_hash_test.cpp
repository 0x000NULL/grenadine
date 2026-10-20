// M2.5: the `--deterministic` state hash. Hash64 against the published XXH64 test vectors, the
// serialized field list of ps2/state_hash.h (what is in, what is left out, no host pointers), the
// per-frame recorder driven by the virtual clock (safe points and idle jumps), and hash.json's
// exact text.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "common/sha256.h"
#include "ps2/clock.h"
#include "ps2/events.h"
#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"
#include "ps2/gs/transfer.h"
#include "ps2/interp.h"
#include "ps2/kernel.h"
#include "ps2/mmio.h"
#include "ps2/state_hash.h"
#include "recomp/ctx.h"
#include "recomp/mem.h"
#include "recomp/state_hash.h"
#include "support/asm.h"

using namespace recomp;
using namespace recomp::rt;
namespace clk = ps2::clock;
using test::mk_itype;

namespace {

struct Guest {
    Ctx* ctx = ctx_create();
    Guest() {
        ps2::kernel_reset();
        ps2::events_reset();
        ps2::mmio_set_sio_sink([](const char*, std::size_t) {});
    }
    ~Guest() {
        ps2::events_set_frame_hook(nullptr, nullptr);
        ps2::events_set_frame_limit(0);
        ps2::kernel_reset();
        ps2::mmio_set_sio_sink(nullptr);
        ctx_destroy(ctx);
    }
};

void count_feed(void* user, const u8*, std::size_t len) { *static_cast<std::size_t*>(user) += len; }

void collect_feed(void* user, const u8* data, std::size_t len) {
    static_cast<std::vector<u8>*>(user)->insert(static_cast<std::vector<u8>*>(user)->end(), data, data + len);
}

std::vector<u8> ctx_bytes(const Ctx* c) {
    std::vector<u8> v;
    ps2::state_serialize_ctx(c, collect_feed, &v);
    return v;
}

constexpr u32 kRoot = 0x00100F00u;
constexpr u32 kCallPc = 0x00100800u;
constexpr u32 kLoop = 0x00100000u;

bool sys(Ctx* ctx, s32 num, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0, u32 pc = kCallPc) {
    ctx->pc = pc;
    ctx->gpr[3].d[0] = static_cast<u64>(static_cast<s64>(num));
    ctx->gpr[4].d[0] = a0;
    ctx->gpr[5].d[0] = a1;
    ctx->gpr[6].d[0] = a2;
    ctx->gpr[7].d[0] = a3;
    return ps2::kernel_syscall(ctx);
}

void setup_main(Ctx* ctx) {
    REQUIRE(sys(ctx, 0x3C, 0x00150000u, 0x01000000u, 0x10000u, 0, kRoot));  // SetupThread
    ctx->gpr[29].d[0] = ctx->gpr[2].d[0];
    ctx->gpr[28].d[0] = 0x00150000u;
}

/// `loop: beq zero, zero, loop ; addiu s0, s0, 1` (2 cycles per unit), pc there.
void spin_guest(Ctx* c) {
    setup_main(c);
    mem_write32(c, kLoop, mk_itype(0x04, 0, 0, -1));
    mem_write32(c, kLoop + 4, mk_itype(0x09, 16, 16, 1));
    c->pc = kLoop;
}

std::string sha_hex(const std::string& s) {
    u8 d[32];
    ps2::Sha256::hash(s.data(), s.size(), d);
    return ps2::sha256_hex(d);
}

}  // namespace

TEST_CASE("state hash: Hash64 is XXH64 (seed 0): published vectors, chunking-independent, digest() is non-destructive") {
    CHECK(Hash64::hash("", 0) == 0xEF46DB3751D8E999ull);
    CHECK(Hash64::hash("a", 1) == 0xD24EC4F1A98C6E5Bull);
    CHECK(Hash64::hash("abc", 3) == 0x44BC2CF5AD770999ull);

    std::vector<u8> data(1000);
    u32 x = 12345;
    for (u8& b : data) {
        x = x * 1103515245u + 12345u;
        b = static_cast<u8>(x >> 16);
    }
    const u64 whole = Hash64::hash(data.data(), data.size());
    for (const std::size_t chunk : {std::size_t{1}, std::size_t{3}, std::size_t{7}, std::size_t{31}, std::size_t{32},
                                    std::size_t{33}, std::size_t{100}}) {
        Hash64 h;
        for (std::size_t off = 0; off < data.size(); off += chunk) {
            h.update(data.data() + off, std::min(chunk, data.size() - off));
            (void)h.digest();  // must not disturb the stream
        }
        CHECK(h.digest() == whole);
    }
    data[999] ^= 1;
    CHECK(Hash64::hash(data.data(), data.size()) != whole);
}

TEST_CASE("state hash: the Ctx field list holds the architectural fields and nothing host- or dispatch-specific") {
    Guest g;
    Ctx* c = g.ctx;
    const std::vector<u8> base = ctx_bytes(c);
    // "CTX1" + gpr 32*16 + hi/lo 32 + pc..cop0_count_bias 6*4 + fpr 32*4 + fcr31/acc 8 + cycles 8
    // + vf 32*16 + vacc 16 + vi 32*4 + cop0_regs 32*4 + pccr/pcr0/pcr1 12 + perf_sync 8
    // + exit_code/exited 8.
    CHECK(base.size() == 4u + 512 + 32 + 24 + 128 + 8 + 8 + 512 + 16 + 128 + 128 + 12 + 8 + 8);
    CHECK(std::memcmp(base.data(), "CTX1", 4) == 0);

    // Left out: host pointers and dispatch bookkeeping.
    c->next_event = 12345;
    c->handover = 1;
    c->pending_irq = 7;
    CHECK(ctx_bytes(c) == base);

    // In: every architectural field changes the bytes. gpr[5].d[1] lands at 4 + 5*16 + 8,
    // little-endian.
    c->gpr[5].d[1] = 0x0102030405060708ull;
    const std::vector<u8> g5 = ctx_bytes(c);
    CHECK(g5[4 + 5 * 16 + 8] == 0x08);
    CHECK(g5[4 + 5 * 16 + 15] == 0x01);
    c->gpr[5].d[1] = 0;
    auto changes = [&](auto&& mutate) {
        Ctx saved = *c;
        mutate();
        const bool changed = ctx_bytes(c) != base;
        *c = saved;
        return changed;
    };
    CHECK(changes([&] { c->hi.d[1] = 1; }));
    CHECK(changes([&] { c->lo.d[0] = 1; }));
    CHECK(changes([&] { c->pc = 4; }));
    CHECK(changes([&] { c->sa = 8; }));
    CHECK(changes([&] { c->cop0_status = 1; }));
    CHECK(changes([&] { c->cop0_cause = 1; }));
    CHECK(changes([&] { c->cop0_epc = 1; }));
    CHECK(changes([&] { c->cop0_count_bias = 1; }));
    CHECK(changes([&] { c->fpr[31] = 1; }));
    CHECK(changes([&] { c->fcr31 = 1; }));
    CHECK(changes([&] { c->acc = 1; }));
    CHECK(changes([&] { c->cycles = 1; }));
    CHECK(changes([&] { c->vf[31].w[3] = 1; }));
    CHECK(changes([&] { c->vacc.w[0] = 1; }));
    CHECK(changes([&] { c->vi[31] = 1; }));
    CHECK(changes([&] { c->cop0_regs[30] = 1; }));
    CHECK(changes([&] { c->cop0_pccr = 1; }));
    CHECK(changes([&] { c->cop0_pcr0 = 1; }));
    CHECK(changes([&] { c->cop0_pcr1 = 1; }));
    CHECK(changes([&] { c->cop0_perf_sync = 1; }));
    CHECK(changes([&] { c->exit_code = 1; }));
    CHECK(changes([&] { c->exited = true; }));
}

TEST_CASE("state hash: RAM, scratchpad, GS and VU memories are in the hash; the host allocation is not") {
    Guest g;
    Ctx* a = g.ctx;
    std::size_t total = 0;
    ps2::state_serialize(a, count_feed, &total);
    const std::size_t ctx_len = ctx_bytes(a).size();
    CHECK(total == ctx_len + 4 + kRamSize + 4 + kSprSize + 4 + 16 * 8 * 2 + 0x80 * 8 + 4 + 4 + 4096 + 4096 + 16384 + 16384 +
                    4 + ps2::gs::kVramBytes + 4 * ps2::gs::transfer::kStateWords + 4 + 32 + 4 + 48 + 4 + 72);

    // Same guest content in a different allocation: same hash.
    Ctx* b = ctx_create();
    REQUIRE(b != nullptr);
    CHECK(b->ram != a->ram);
    const u64 h0 = state_hash64(a);
    CHECK(state_hash64(b) == h0);
    CHECK(state_sha256(b) == state_sha256(a));
    ctx_destroy(b);

    a->ram[kRamSize - 1] = 1;
    CHECK(state_hash64(a) != h0);
    a->ram[kRamSize - 1] = 0;
    a->spr[100] = 1;
    CHECK(state_hash64(a) != h0);
    a->spr[100] = 0;
    a->vu1_mem[16383] = 1;
    CHECK(state_hash64(a) != h0);
    a->vu1_mem[16383] = 0;
    CHECK(state_hash64(a) == h0);
    (void)ps2::gs::gp_write(ps2::gs::kRegXyz2, 0x1234);
    CHECK(state_hash64(a) != h0);
    ps2::gs::reset();
    CHECK(state_hash64(a) == h0);
    ps2::gs::set_imr(0x7F00);  // not the reset value (0xFF00, everything masked)
    CHECK(state_hash64(a) != h0);
    ps2::gs::reset();
    // GS local memory (M3.4): the last byte of VRAM and the transfer state are in the hash.
    ps2::gs::vram_write32(ps2::gs::kVramWords - 1, 0x01000000u);
    CHECK(state_hash64(a) != h0);
    ps2::gs::reset();
    CHECK(state_hash64(a) == h0);
    (void)ps2::gs::gp_write(ps2::gs::kRegTrxreg, 1ull << 32 | 1u);
    (void)ps2::gs::gp_write(ps2::gs::kRegTrxdir, 0);  // host->local transfer now running
    (void)ps2::gs::gp_write(ps2::gs::kRegTrxreg, 0);
    const u64 h_trx = state_hash64(a);
    CHECK(h_trx != h0);
    ps2::gs::reset();
    // CSR's clock bits are read at ctx->cycles without syncing anything: two reads agree.
    a->cycles = clk::vblank_start_cycle(1);
    const u64 h1 = state_hash64(a);
    CHECK(state_hash64(a) == h1);
}

TEST_CASE("state recorder: one record per VBLANK start at the safe point after it, identical across runs, no effect on the guest") {
    auto run_once = [](bool record, std::string& json, std::string& final_sha, u64& s0) {
        Guest g;
        Ctx* c = g.ctx;
        spin_guest(c);
        StateRecorder rec("interp");
        if (record) rec.attach();
        ps2::events_set_frame_limit(3);
        ps2::interp_run(c, 100000000);
        CHECK(c->exited);
        CHECK(c->exit_code == 0);
        rec.finish(c);
        rec.detach();
        if (record) {
            REQUIRE(rec.frames().size() == 3);
            for (u64 k = 1; k <= 3; ++k) {
                const FrameHash& f = rec.frames()[k - 1];
                CHECK(f.frame == k);
                CHECK(f.cycle >= clk::vblank_start_cycle(k));
                CHECK(f.cycle < clk::vblank_start_cycle(k) + 2);  // the next 2-cycle unit boundary
                CHECK(f.stdout_bytes == 0);
                CHECK(f.stdout_hash == Hash64::hash("", 0));
            }
            CHECK(rec.frames()[0].state != rec.frames()[1].state);
        }
        json = rec.json();
        final_sha = rec.final_state_sha256();
        s0 = c->gpr[16].d[0];
    };
    std::string j1, j2, j3, f1, f2, f3;
    u64 s1 = 0, s2 = 0, s3 = 0;
    run_once(true, j1, f1, s1);
    run_once(true, j2, f2, s2);
    run_once(false, j3, f3, s3);
    CHECK(j1 == j2);
    CHECK(f1 == f2);
    CHECK(f3 == f1);  // hashing never changes what the guest does
    CHECK(s3 == s1);
    CHECK(j1.rfind("{\"format\":\"recomp-hash-1\",\"mode\":\"interp\",\n\"frames\":[\n{\"frame\":1,\"cycle\":", 0) == 0);
    CHECK(j1.find("\n\"final\":{\"frame\":3,") != std::string::npos);
}

TEST_CASE("state recorder: an idle jump over several fields records each of them with the state it observed") {
    Guest g;
    Ctx* c = g.ctx;
    setup_main(c);
    StateRecorder rec("interp");
    rec.attach();
    ps2::events_set_frame_limit(4);
    REQUIRE(sys(c, 0x32));  // SleepThread: idles to the stop
    CHECK(c->exited);
    rec.detach();
    REQUIRE(rec.frames().size() == 4);
    for (u64 k = 1; k <= 4; ++k) {
        CHECK(rec.frames()[k - 1].frame == k);
        CHECK(rec.frames()[k - 1].cycle == clk::vblank_start_cycle(4));
        CHECK(rec.frames()[k - 1].state == rec.frames()[0].state);
    }
}

TEST_CASE("state recorder: the stdout tee counts and hashes every byte; hash.json's final record") {
    Guest g;
    Ctx* c = g.ctx;
    StateRecorder rec("translated");
    rec.on_stdout("ab", 2);
    rec.on_stdout("c", 1);
    c->cycles = clk::vblank_start_cycle(2) + 5;
    c->exit_code = 7;
    rec.finish(c);
    CHECK(rec.final_stdout_sha256() == sha_hex("abc"));
    CHECK(rec.final_state_sha256() == state_sha256(c));
    const std::string want = std::string("{\"format\":\"recomp-hash-1\",\"mode\":\"translated\",\n\"frames\":[],\n") +
                             "\"final\":{\"frame\":2,\"cycle\":" + std::to_string(c->cycles) +
                             ",\"exit_code\":7,\"state_sha256\":\"" + state_sha256(c) +
                             "\",\"stdout_bytes\":3,\"stdout_sha256\":\"" + sha_hex("abc") + "\"}}\n";
    CHECK(rec.json() == want);
}
