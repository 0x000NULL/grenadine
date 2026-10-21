// HLE audsrv: the PCM stream the guest plays through ps2sdk's open audsrv IRX, and where it goes on
// the host (M4.2, DECISIONS #57). The RPC server is platforms/ps2/src/iop/audsrv.cpp; this header
// is the stream model (pure, unit-tested) and the output side.
//
// Output: 48000 Hz, 16-bit signed, stereo - the SPU2's native rate, which audsrv converts every
// format to. The consumer drains the guest's ring once per period of 512 output frames (audsrv's
// SPU2 block: 512 / 48000 s = 10.667 ms = exactly 3145728 EE cycles); period k ends at EE cycle
// k * kPeriodCycles, so everything below is a pure function of the guest and the virtual clock
// (ps2/clock.h), never of wall time.
//
// Stream (one per audsrv instance, reset by audsrv_set_format):
//   * formats: exactly the table audsrv's upsamplers accept (format_supported); anything else is
//     AUDSRV_ERR_FORMAT_NOT_SUPPORTED, as on the IOP;
//   * ring: audsrv's size, 10 * feed bytes where feed = ((512 * freq) / 48000) << shift (shift: +1
//     for 16-bit, +1 for stereo). audsrv_set_format sets writepos = 0 and readpos =
//     (5 * feed) & ~3, so audsrv_available() (readpos - writepos) answers (5 * feed) & ~3 and the
//     rest, 10 * feed - ((5 * feed) & ~3), is queued; here the queued part is silence (DECISIONS
//     #64: audsrv replays whatever the ring held); available + queued = capacity;
//   * conversion: sample-and-hold from the input rate (output frame i of a period uses input
//     frame floor((phase + i * freq) / 48000), phase carried between periods in 1/48000 input
//     frames, exact for every rate; audsrv's own lookup tables are the same zero-order hold, with
//     rounded steps), 8-bit input is unsigned ((u - 128) << 8), mono is copied to both channels,
//     then the volume scales linearly: s * vol / 0x3FFF, vol in SPU2 units 0..0x3FFF (audsrv.c's
//     MAX_VOLUME from its spu.h; the IOP writes it to core 1's BVOL, its master volume stays at
//     0x3FFF, and 0x3FFF is taken as unity, DECISIONS #64);
//   * underrun: a period, while playing, in which the ring holds fewer input frames than the
//     period reads. What is there is played, the rest of the period is silence, and the counter
//     goes up by one. A period while not playing (before the first play_audio, after stop_audio)
//     is silence and never an underrun.
#pragma once
#include <string>
#include <vector>

#include "common/types.h"
#include "ps2/clock.h"

namespace ps2::iop::audio {

inline constexpr u32 kOutRate = 48000;
inline constexpr u32 kPeriodFrames = 512;
inline constexpr u64 kPeriodCycles = clock::kEeHz * kPeriodFrames / kOutRate;  // 3145728
static_assert(clock::kEeHz * kPeriodFrames % kOutRate == 0, "a period is a whole number of EE cycles");

// audsrv.h error codes (the IOP answers some negated, some positive; see audsrv.cpp).
inline constexpr s32 kErrNoError = 0x0000;
inline constexpr s32 kErrNotInitialized = 0x0001;
inline constexpr s32 kErrFormatNotSupported = 0x0003;
inline constexpr s32 kErrArgs = 0x0005;
inline constexpr s32 kErrNoDisc = 0x0006;

/// audsrv.c's MAX_VOLUME (iop/sound/audsrv/src/spu.h): SET_VOLUME accepts 0..0x3FFF, the default.
inline constexpr u32 kMaxVolume = 0x3FFF;

/// One output frame.
struct Frame {
    s16 l = 0;
    s16 r = 0;
    bool operator==(const Frame&) const = default;
};

/// True for the formats audsrv's upsampler table lists: 11025 (8/16-bit, mono/stereo), 12000
/// (16-bit stereo), 22050 (8-bit mono, 16-bit mono/stereo), 24000 (16-bit stereo), 32000 / 44100
/// (8-bit mono, 16-bit mono/stereo), 48000 (16-bit mono/stereo).
bool format_supported(s32 freq, s32 bits, s32 channels);

/// One input frame at `p` (bits/channels as set) as a stereo output frame, before the volume.
Frame decode_frame(const u8* p, u32 bits, u32 channels);

class Stream {
public:
    Stream();
    /// audsrv_set_format: 0, or -kErrFormatNotSupported (nothing changes then). Resets the ring
    /// (prefilled with silence, see above) and the conversion phase.
    s32 set_format(s32 freq, s32 bits, s32 channels);
    u32 freq() const { return freq_; }
    u32 bits() const { return bits_; }
    u32 channels() const { return channels_; }
    u32 frame_bytes() const { return frame_bytes_; }

    u32 capacity() const { return static_cast<u32>(ring_.size()); }
    u32 queued() const { return size_; }
    u32 available() const { return capacity() - size_; }
    /// audsrv_play_audio: copies min(n, available()) bytes into the ring; returns that count.
    u32 write(const u8* data, u32 n);

    /// 0..kMaxVolume (the caller validates).
    void set_volume(u32 volume) { volume_ = volume; }
    u32 volume() const { return volume_; }

    /// Input frames the next period reads (the hold position of its last output frame + 1).
    u32 frames_needed() const;
    /// Renders one period of playing into `out` and consumes its input frames. Returns true for
    /// an underrun (fewer queued frames than frames_needed(); the missing tail is silence).
    bool period(Frame out[kPeriodFrames]);

private:
    u8 at(u32 offset) const { return ring_[(head_ + offset) % ring_.size()]; }

    std::vector<u8> ring_;  // fixed size = capacity; queued bytes start at head_
    u32 head_ = 0;
    u32 size_ = 0;
    u32 freq_ = 0, bits_ = 0, channels_ = 0, frame_bytes_ = 0;
    u64 phase_ = 0;  // position of the next output frame, in 1/kOutRate input frames (< kOutRate)
    u32 volume_ = kMaxVolume;
};

// -------------------------------------------------------------------------------- output
/// `--audio-wav <file>`: every emitted period is also written there (RIFF/WAVE PCM, 48000 Hz,
/// 16-bit, stereo; the sizes are patched in by finish()). False with `error` if the file cannot
/// be created. Survives kernel_reset (configuration, like the pad script).
bool set_wav_path(const std::string& path, std::string& error);

/// Windows (_WIN32): plays the emitted periods on the default output device through waveOut
/// (winmm.dll from System32, loaded at run time; missing = no live output). The device is opened
/// at the first emitted period; when its queue is full the emitting thread waits, so a run that
/// plays audio is paced to the device. Only for runs that are not deterministic. Returns true
/// when enabled. Elsewhere: does nothing and returns false (the Linux binary is headless).
bool enable_live_output();

/// Called by the audsrv HLE for every emitted period (from its first played period on): counts
/// it (and the underrun), hashes it and hands it to the WAV file and the live output.
void emit(const Frame* frames, u32 n, bool underrun);

/// Totals of this run (reset by kernel_reset).
struct Stats {
    bool used = false;   // audsrv was initialized at least once
    u64 periods = 0;     // periods emitted
    u64 underruns = 0;
};
Stats stats();

/// State hash item 8 (ps2/state_hash.h): periods emitted (u64 LE), underruns (u64 LE), then the
/// SHA-256 of every emitted frame so far (l, r as s16 LE) - the WAV's data bytes. 48 bytes.
void state_bytes(u8 out[48]);

/// End of run: completes the WAV file and, when audsrv was used or a WAV was asked for, prints
/// "recomp: audio: ..." with the period and underrun counts to stderr. Idempotent.
void finish();

// The parts the HLE and the live output share (not for other callers).
namespace detail {
void stats_reset();
void mark_used();
void live_write(const Frame* frames, u32 n);
void live_close();
}  // namespace detail

}  // namespace ps2::iop::audio
