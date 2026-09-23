// `--deterministic` state hashing. See recomp/state_hash.h.
#include "recomp/state_hash.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <utility>

#include "ps2/clock.h"
#include "ps2/events.h"
#include "ps2/mmio.h"
#include "ps2/state_hash.h"

namespace recomp::rt {

namespace {

// XXH64 constants (xxHash specification).
constexpr u64 kP1 = 0x9E3779B185EBCA87ull;
constexpr u64 kP2 = 0xC2B2AE3D27D4EB4Full;
constexpr u64 kP3 = 0x165667B19E3779F9ull;
constexpr u64 kP4 = 0x85EBCA77C2B2AE63ull;
constexpr u64 kP5 = 0x27D4EB2F165667C5ull;

constexpr u64 rotl(u64 x, int r) { return (x << r) | (x >> (64 - r)); }

/// Little-endian loads whatever the host byte order is.
inline u64 load64(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
    if constexpr (std::endian::native == std::endian::big) v = __builtin_bswap64(v);
    return v;
}
inline u32 load32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    if constexpr (std::endian::native == std::endian::big) v = __builtin_bswap32(v);
    return v;
}

inline u64 round64(u64 acc, u64 input) {
    acc += input * kP2;
    acc = rotl(acc, 31);
    return acc * kP1;
}
inline u64 merge64(u64 acc, u64 v) {
    acc ^= round64(0, v);
    return acc * kP1 + kP4;
}

std::string hex64(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

void feed_hash64(void* user, const u8* data, std::size_t len) { static_cast<Hash64*>(user)->update(data, len); }
void feed_sha256(void* user, const u8* data, std::size_t len) { static_cast<ps2::Sha256*>(user)->update(data, len); }

// The active recorder (the SIO sink and the frame hook are plain function pointers).
StateRecorder* g_active = nullptr;

void frame_hook(Ctx* ctx, u64 first, u64 last, void* user) {
    static_cast<StateRecorder*>(user)->on_frames(ctx, first, last);
}

void stdout_tee(const char* bytes, std::size_t len) {
    if (!len) return;
    std::fwrite(bytes, 1, len, stdout);
    if (g_active) g_active->on_stdout(bytes, len);
}

}  // namespace

// --------------------------------------------------------------------------------- Hash64
void Hash64::reset() {
    v_[0] = kP1 + kP2;
    v_[1] = kP2;
    v_[2] = 0;
    v_[3] = 0 - kP1;
    buf_len_ = 0;
    total_ = 0;
}

void Hash64::update(const void* data, std::size_t len) {
    const u8* p = static_cast<const u8*>(data);
    total_ += len;
    if (buf_len_) {
        const std::size_t take = std::min(len, sizeof buf_ - buf_len_);
        std::memcpy(buf_ + buf_len_, p, take);
        buf_len_ += take;
        p += take;
        len -= take;
        if (buf_len_ < sizeof buf_) return;
        for (int i = 0; i < 4; ++i) v_[i] = round64(v_[i], load64(buf_ + 8 * i));
        buf_len_ = 0;
    }
    u64 v0 = v_[0], v1 = v_[1], v2 = v_[2], v3 = v_[3];
    while (len >= 32) {
        v0 = round64(v0, load64(p));
        v1 = round64(v1, load64(p + 8));
        v2 = round64(v2, load64(p + 16));
        v3 = round64(v3, load64(p + 24));
        p += 32;
        len -= 32;
    }
    v_[0] = v0;
    v_[1] = v1;
    v_[2] = v2;
    v_[3] = v3;
    if (len) {
        std::memcpy(buf_, p, len);
        buf_len_ = len;
    }
}

u64 Hash64::digest() const {
    u64 h;
    if (total_ >= 32) {
        h = rotl(v_[0], 1) + rotl(v_[1], 7) + rotl(v_[2], 12) + rotl(v_[3], 18);
        for (int i = 0; i < 4; ++i) h = merge64(h, v_[i]);
    } else {
        h = kP5;  // seed 0
    }
    h += total_;
    const u8* p = buf_;
    std::size_t len = buf_len_;
    while (len >= 8) {
        h ^= round64(0, load64(p));
        h = rotl(h, 27) * kP1 + kP4;
        p += 8;
        len -= 8;
    }
    if (len >= 4) {
        h ^= static_cast<u64>(load32(p)) * kP1;
        h = rotl(h, 23) * kP2 + kP3;
        p += 4;
        len -= 4;
    }
    while (len > 0) {
        h ^= static_cast<u64>(*p) * kP5;
        h = rotl(h, 11) * kP1;
        ++p;
        --len;
    }
    h ^= h >> 33;
    h *= kP2;
    h ^= h >> 29;
    h *= kP3;
    h ^= h >> 32;
    return h;
}

u64 Hash64::hash(const void* data, std::size_t len) {
    Hash64 h;
    h.update(data, len);
    return h.digest();
}

// ------------------------------------------------------------------------------ state hashes
u64 state_hash64(const Ctx* ctx) {
    Hash64 h;
    ps2::state_serialize(ctx, feed_hash64, &h);
    return h.digest();
}

std::string state_sha256(const Ctx* ctx) {
    ps2::Sha256 s;
    ps2::state_serialize(ctx, feed_sha256, &s);
    u8 d[32];
    s.finish(d);
    return ps2::sha256_hex(d);
}

// ------------------------------------------------------------------------------- recorder
StateRecorder::StateRecorder(std::string mode) : mode_(std::move(mode)) {}

StateRecorder::~StateRecorder() { detach(); }

void StateRecorder::attach() {
    if (attached_) return;
    g_active = this;
    ps2::events_set_frame_hook(frame_hook, this);
    ps2::mmio_set_sio_sink(stdout_tee);
    attached_ = true;
}

void StateRecorder::detach() {
    if (!attached_) return;
    ps2::events_set_frame_hook(nullptr, nullptr);
    ps2::mmio_set_sio_sink(nullptr);
    if (g_active == this) g_active = nullptr;
    attached_ = false;
}

void StateRecorder::on_frames(const Ctx* ctx, u64 first, u64 last) {
    FrameHash f;
    f.cycle = ctx->cycles;
    f.state = state_hash64(ctx);
    f.stdout_bytes = stdout_bytes_;
    f.stdout_hash = stdout64_.digest();
    for (u64 k = first; k <= last && k != 0; ++k) {
        f.frame = k;
        frames_.push_back(f);
    }
}

void StateRecorder::on_stdout(const char* bytes, std::size_t len) {
    stdout64_.update(bytes, len);
    stdout_sha_.update(bytes, len);
    stdout_bytes_ += len;
}

void StateRecorder::finish(const Ctx* ctx) {
    finished_ = true;
    final_frame_ = ps2::clock::vblank_starts(ctx->cycles);
    final_cycle_ = ctx->cycles;
    final_exit_ = ctx->exit_code;
    final_state_sha_ = state_sha256(ctx);
    ps2::Sha256 copy = stdout_sha_;  // finish() consumes its object; keep ours usable
    u8 d[32];
    copy.finish(d);
    final_stdout_sha_ = ps2::sha256_hex(d);
}

std::string StateRecorder::json() const {
    std::string j = "{\"format\":\"recomp-hash-1\",\"mode\":\"" + mode_ + "\",\n\"frames\":[";
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        const FrameHash& f = frames_[i];
        j += i ? ",\n" : "\n";
        j += "{\"frame\":" + std::to_string(f.frame) + ",\"cycle\":" + std::to_string(f.cycle) + ",\"state\":\"" +
             hex64(f.state) + "\",\"stdout_bytes\":" + std::to_string(f.stdout_bytes) + ",\"stdout\":\"" +
             hex64(f.stdout_hash) + "\"}";
    }
    j += "],\n\"final\":";
    if (!finished_) {
        j += "null";
    } else {
        j += "{\"frame\":" + std::to_string(final_frame_) + ",\"cycle\":" + std::to_string(final_cycle_) +
             ",\"exit_code\":" + std::to_string(final_exit_) + ",\"state_sha256\":\"" + final_state_sha_ +
             "\",\"stdout_bytes\":" + std::to_string(stdout_bytes_) + ",\"stdout_sha256\":\"" + final_stdout_sha_ + "\"}";
    }
    j += "}\n";
    return j;
}

bool StateRecorder::write_json(const char* path) const {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    const std::string j = json();
    const bool ok = std::fwrite(j.data(), 1, j.size(), f) == j.size();
    return std::fclose(f) == 0 && ok;
}

}  // namespace recomp::rt
