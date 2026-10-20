// Guest state serialization for the determinism hash (ps2/state_hash.h).
#include "ps2/state_hash.h"

#include "ps2/gs.h"
#include "ps2/gs/local_memory.h"
#include "ps2/gs/transfer.h"
#include "ps2/iop/audio.h"
#include "ps2/iop/memcard.h"
#include "ps2/iop/pad.h"

namespace ps2 {

namespace {

using recomp::rt::Ctx;

/// Little-endian byte writer over a small staging buffer, flushed to the feed.
class Writer {
public:
    Writer(StateFeed feed, void* user) : feed_(feed), user_(user) {}
    ~Writer() { flush(); }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    void tag(const char (&t)[5]) { bytes(reinterpret_cast<const u8*>(t), 4); }
    void u32le(u32 v) {
        for (int i = 0; i < 4; ++i) byte(static_cast<u8>(v >> (8 * i)));
    }
    void u64le(u64 v) {
        for (int i = 0; i < 8; ++i) byte(static_cast<u8>(v >> (8 * i)));
    }
    void q(const u128& v) {
        u64le(v.d[0]);
        u64le(v.d[1]);
    }
    /// Raw guest bytes (already in guest order): passed through without staging.
    void bytes(const u8* p, std::size_t n) {
        flush();
        if (n) feed_(user_, p, n);
    }
    void flush() {
        if (len_) feed_(user_, buf_, len_);
        len_ = 0;
    }

private:
    void byte(u8 b) {
        if (len_ == sizeof buf_) flush();
        buf_[len_++] = b;
    }
    StateFeed feed_;
    void* user_;
    u8 buf_[512];
    std::size_t len_ = 0;
};

void write_ctx(const Ctx* c, Writer& w) {
    w.tag("CTX1");
    for (const u128& r : c->gpr) w.q(r);
    w.q(c->hi);
    w.q(c->lo);
    w.u32le(c->pc);
    w.u32le(c->sa);
    w.u32le(c->cop0_status);
    w.u32le(c->cop0_cause);
    w.u32le(c->cop0_epc);
    w.u32le(c->cop0_count_bias);
    for (const u32 f : c->fpr) w.u32le(f);
    w.u32le(c->fcr31);
    w.u32le(c->acc);
    w.u64le(c->cycles);
    for (const u128& r : c->vf) w.q(r);
    w.q(c->vacc);
    for (const u32 v : c->vi) w.u32le(v);
    for (const u32 v : c->cop0_regs) w.u32le(v);
    w.u32le(c->cop0_pccr);
    w.u32le(c->cop0_pcr0);
    w.u32le(c->cop0_pcr1);
    w.u64le(c->cop0_perf_sync);
    w.u32le(static_cast<u32>(c->exit_code));
    w.u32le(c->exited ? 1u : 0u);
}

}  // namespace

void state_serialize_ctx(const Ctx* ctx, StateFeed feed, void* user) {
    Writer w(feed, user);
    write_ctx(ctx, w);
}

void state_serialize(const Ctx* ctx, StateFeed feed, void* user) {
    Writer w(feed, user);
    write_ctx(ctx, w);

    w.tag("RAM1");
    w.bytes(ctx->ram, recomp::rt::kRamSize);
    w.tag("SPR1");
    w.bytes(ctx->spr, recomp::rt::kSprSize);

    w.tag("GS01");
    // gs::mmio_read has no side effect except for CSR, which syncs the DMAC; CSR is read with
    // csr_read instead. The Ctx is only passed through to the device, which does not write it.
    Ctx* dev = const_cast<Ctx*>(ctx);
    for (u32 i = 0; i < 16; ++i) w.u64le(gs::mmio_read(dev, 0x12000000u + 16u * i, 8));
    for (u32 i = 0; i < 16; ++i) {
        w.u64le(i == 0 ? gs::csr_read(ctx->cycles) : gs::mmio_read(dev, 0x12001000u + 16u * i, 8));
    }
    for (u32 a = 0; a < gs::kGpRegs; ++a) w.u64le(gs::gp_read(a));
    w.u32le(gs::packed_q());

    w.tag("VU01");
    w.bytes(ctx->vu0_micro, sizeof ctx->vu0_micro);
    w.bytes(ctx->vu0_mem, sizeof ctx->vu0_mem);
    w.bytes(ctx->vu1_micro, sizeof ctx->vu1_micro);
    w.bytes(ctx->vu1_mem, sizeof ctx->vu1_mem);

    w.tag("GSM1");
    w.bytes(gs::vram_bytes(), gs::kVramBytes);
    u32 trx[gs::transfer::kStateWords];
    gs::transfer::serialize(trx);
    for (const u32 v : trx) w.u32le(v);

    w.tag("PAD1");
    w.bytes(iop::pad::input_digest(), 32);

    w.tag("AUD1");
    u8 audio[48];
    iop::audio::state_bytes(audio);
    w.bytes(audio, sizeof audio);

    w.tag("MC01");
    u8 cards[72];
    iop::mc::state_bytes(cards);
    w.bytes(cards, sizeof cards);
}

}  // namespace ps2
