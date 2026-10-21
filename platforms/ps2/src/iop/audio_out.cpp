// The audsrv stream model and the output side: WAV dump, digest, statistics (ps2/iop/audio.h,
// M4.2, DECISIONS #57). The live device (Windows) is audio_live.cpp.
//
// Behaviour references (read only, nothing copied; LICENSES.md): ps2sdk iop/sound/audsrv/src
// audsrv.c (ring size and prefill in audsrv_set_format, available/queued, play_audio's limit to
// what is available, the play thread's 512-frame block) and upsamplers.c (the format table and
// the zero-order hold it implements with lookup tables).
#include "ps2/iop/audio.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "common/sha256.h"

namespace ps2::iop::audio {

// ------------------------------------------------------------------------------- stream
bool format_supported(s32 freq, s32 bits, s32 channels) {
    struct F {
        s32 freq, bits, channels;
    };
    static constexpr F kTable[] = {
        {11025, 8, 1},  {11025, 8, 2},  {11025, 16, 1}, {11025, 16, 2}, {12000, 16, 2}, {22050, 8, 1},
        {22050, 16, 1}, {22050, 16, 2}, {24000, 16, 2}, {32000, 8, 1},  {32000, 16, 1}, {32000, 16, 2},
        {44100, 8, 1},  {44100, 16, 1}, {44100, 16, 2}, {48000, 16, 1}, {48000, 16, 2},
    };
    for (const F& f : kTable)
        if (f.freq == freq && f.bits == bits && f.channels == channels) return true;
    return false;
}

namespace {
s16 sample16(const u8* p) { return static_cast<s16>(static_cast<u16>(p[0] | (p[1] << 8))); }
s16 sample8(u8 u) { return static_cast<s16>((static_cast<int>(u) - 128) * 256); }
s16 scale(s16 s, u32 volume) { return static_cast<s16>(static_cast<int>(s) * static_cast<int>(volume) / static_cast<int>(kMaxVolume)); }
}  // namespace

Frame decode_frame(const u8* p, u32 bits, u32 channels) {
    Frame f;
    if (bits == 16) {
        f.l = sample16(p);
        f.r = channels == 2 ? sample16(p + 2) : f.l;
    } else {
        f.l = sample8(p[0]);
        f.r = channels == 2 ? sample8(p[1]) : f.l;
    }
    return f;
}

Stream::Stream() { set_format(48000, 16, 2); }

s32 Stream::set_format(s32 freq, s32 bits, s32 channels) {
    if (!format_supported(freq, bits, channels)) return -kErrFormatNotSupported;
    freq_ = static_cast<u32>(freq);
    bits_ = static_cast<u32>(bits);
    channels_ = static_cast<u32>(channels);
    frame_bytes_ = (bits_ / 8) * channels_;
    u32 shift = 0;
    if (bits_ == 16) ++shift;
    if (channels_ == 2) ++shift;
    const u32 feed = ((kPeriodFrames * freq_) / kOutRate) << shift;
    ring_.assign(feed * 10, 0);
    head_ = 0;
    // audsrv_set_format: writepos 0, readpos (5 * feed) & ~3, so available() = readpos and the
    // play thread first reads the capacity - readpos bytes from readpos to the end (silence here).
    size_ = capacity() - ((feed * 5) & ~3u);
    phase_ = 0;
    return kErrNoError;
}

u32 Stream::write(const u8* data, u32 n) {
    n = std::min(n, available());
    const u32 cap = capacity();
    u32 tail = (head_ + size_) % cap;
    for (u32 i = 0; i < n; ++i) {
        ring_[tail] = data[i];
        if (++tail == cap) tail = 0;
    }
    size_ += n;
    return n;
}

u32 Stream::frames_needed() const {
    return static_cast<u32>((phase_ + static_cast<u64>(kPeriodFrames - 1) * freq_) / kOutRate) + 1;
}

bool Stream::period(Frame out[kPeriodFrames]) {
    const u32 have = size_ / frame_bytes_;
    const u32 needed = frames_needed();
    u8 frame[4];
    for (u32 i = 0; i < kPeriodFrames; ++i) {
        const u32 idx = static_cast<u32>((phase_ + static_cast<u64>(i) * freq_) / kOutRate);
        if (idx >= have) {
            out[i] = Frame{};
            continue;
        }
        for (u32 b = 0; b < frame_bytes_; ++b) frame[b] = at(idx * frame_bytes_ + b);
        const Frame f = decode_frame(frame, bits_, channels_);
        out[i] = Frame{scale(f.l, volume_), scale(f.r, volume_)};
    }
    const u64 next = phase_ + static_cast<u64>(kPeriodFrames) * freq_;
    const u32 consumed = std::min(static_cast<u32>(next / kOutRate), have);
    phase_ = next % kOutRate;
    head_ = (head_ + consumed * frame_bytes_) % capacity();
    size_ -= consumed * frame_bytes_;
    return have < needed;
}

// ------------------------------------------------------------------------------- output
namespace {

struct Totals {
    Stats stats;
    Sha256 digest;
};

struct Wav {
    std::FILE* file = nullptr;
    std::string path;
    u64 data_bytes = 0;
    bool failed = false;
};

Totals& T() {
    static Totals t;
    return t;
}
Wav& W() {
    static Wav w;
    return w;
}
bool g_finished = false;

void put32(u8* p, u32 v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
}
void put16(u8* p, u16 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
}

/// The 44-byte RIFF/WAVE header for `data_bytes` of 48000 Hz 16-bit stereo PCM.
void wav_header(u8 h[44], u64 data_bytes) {
    const u32 data = data_bytes > 0xFFFFFFFFull - 36 ? 0xFFFFFFFFu - 36 : static_cast<u32>(data_bytes);
    std::memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + data);
    std::memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1);  // PCM
    put16(h + 22, 2);
    put32(h + 24, kOutRate);
    put32(h + 28, kOutRate * 4);
    put16(h + 32, 4);
    put16(h + 34, 16);
    std::memcpy(h + 36, "data", 4);
    put32(h + 40, data);
}

}  // namespace

bool set_wav_path(const std::string& path, std::string& error) {
    Wav& w = W();
    if (w.file) std::fclose(w.file);
    w = Wav{};
    w.file = std::fopen(path.c_str(), "wb");
    if (!w.file) {
        error = "cannot create " + path;
        return false;
    }
    w.path = path;
    u8 h[44];
    wav_header(h, 0);
    if (std::fwrite(h, 1, sizeof h, w.file) != sizeof h) w.failed = true;
    g_finished = false;
    return true;
}

void emit(const Frame* frames, u32 n, bool underrun) {
    Totals& t = T();
    ++t.stats.periods;
    if (underrun) ++t.stats.underruns;
    Wav& w = W();
    u8 bytes[kPeriodFrames * 4];
    for (u32 base = 0; base < n; base += kPeriodFrames) {
        const u32 count = std::min(n - base, kPeriodFrames);
        for (u32 i = 0; i < count; ++i) {
            put16(bytes + 4 * i, static_cast<u16>(frames[base + i].l));
            put16(bytes + 4 * i + 2, static_cast<u16>(frames[base + i].r));
        }
        t.digest.update(bytes, 4 * count);
        if (w.file) {
            if (std::fwrite(bytes, 1, 4 * count, w.file) != 4 * count) w.failed = true;
            w.data_bytes += 4 * count;
        }
    }
    detail::live_write(frames, n);
}

Stats stats() { return T().stats; }

void state_bytes(u8 out[48]) {
    const Totals& t = T();
    for (int i = 0; i < 8; ++i) out[i] = static_cast<u8>(t.stats.periods >> (8 * i));
    for (int i = 0; i < 8; ++i) out[8 + i] = static_cast<u8>(t.stats.underruns >> (8 * i));
    Sha256 copy = t.digest;
    copy.finish(out + 16);
}

void finish() {
    if (g_finished) return;
    g_finished = true;
    detail::live_close();
    Wav& w = W();
    const Stats& s = T().stats;
    if (w.file) {
        u8 h[44];
        wav_header(h, w.data_bytes);
        if (std::fseek(w.file, 0, SEEK_SET) != 0 || std::fwrite(h, 1, sizeof h, w.file) != sizeof h) w.failed = true;
        if (std::fclose(w.file) != 0) w.failed = true;
        w.file = nullptr;
    }
    if (!s.used && w.path.empty()) return;
    std::fprintf(stderr, "recomp: audio: %llu periods of %u frames at %u Hz (%.3f s), underruns %llu",
                 static_cast<unsigned long long>(s.periods), kPeriodFrames, kOutRate,
                 static_cast<double>(s.periods) * kPeriodFrames / kOutRate,
                 static_cast<unsigned long long>(s.underruns));
    if (!w.path.empty()) std::fprintf(stderr, ", wav %s%s", w.path.c_str(), w.failed ? " (WRITE FAILED)" : "");
    std::fprintf(stderr, "\n");
}

namespace detail {
void stats_reset() { T() = Totals{}; }
void mark_used() { T().stats.used = true; }
}  // namespace detail

}  // namespace ps2::iop::audio
