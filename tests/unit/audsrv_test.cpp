// M4.2 audsrv stream model (ps2/iop/audio.h): the format table, sample conversion, audsrv's ring
// size and prefill, the sample-and-hold resampler's exact consumption, the underrun accounting
// and the volume. Expected values are derived from the rules in audio.h (ps2sdk audsrv's ring
// formula and format table), written independently of the code under test.
#define DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
#include <doctest.h>

#include <vector>

#include "ps2/iop/audio.h"

using namespace recomp;
namespace au = ps2::iop::audio;

namespace {

std::vector<u8> s16_frames(const std::vector<int>& samples) {
    std::vector<u8> b;
    for (const int v : samples) {
        b.push_back(static_cast<u8>(v & 0xFF));
        b.push_back(static_cast<u8>((v >> 8) & 0xFF));
    }
    return b;
}

/// Drains the silence audsrv_set_format leaves queued (whole periods while that many are there).
/// Returns the number of periods played.
u64 drain_prefill(au::Stream& s) {
    au::Frame out[au::kPeriodFrames];
    u64 n = 0;
    while (s.queued() >= s.frames_needed() * s.frame_bytes()) {
        REQUIRE_FALSE(s.period(out));
        for (const au::Frame& f : out) REQUIRE(f == au::Frame{});
        ++n;
    }
    return n;
}

}  // namespace

TEST_CASE("audio: the period is 512 frames at 48 kHz, exactly 3145728 EE cycles") {
    CHECK(au::kPeriodCycles == 3145728u);
    CHECK(au::kPeriodCycles * au::kOutRate == ps2::clock::kEeHz * au::kPeriodFrames);
}

TEST_CASE("audio: the formats are audsrv's upsampler table") {
    CHECK(au::format_supported(48000, 16, 2));
    CHECK(au::format_supported(48000, 16, 1));
    CHECK(au::format_supported(44100, 16, 2));
    CHECK(au::format_supported(44100, 8, 1));
    CHECK(au::format_supported(32000, 16, 1));
    CHECK(au::format_supported(24000, 16, 2));
    CHECK(au::format_supported(22050, 16, 1));
    CHECK(au::format_supported(22050, 8, 1));
    CHECK(au::format_supported(12000, 16, 2));
    CHECK(au::format_supported(11025, 8, 2));
    CHECK_FALSE(au::format_supported(48000, 8, 2));   // no 8-bit at 48 kHz
    CHECK_FALSE(au::format_supported(22050, 8, 2));   // 22050 8-bit is mono only
    CHECK_FALSE(au::format_supported(24000, 16, 1));  // 12/24 kHz are 16-bit stereo only
    CHECK_FALSE(au::format_supported(8000, 16, 2));
    CHECK_FALSE(au::format_supported(48000, 16, 3));
    au::Stream s;
    const u32 cap = s.capacity();
    CHECK(s.set_format(8000, 16, 2) == -au::kErrFormatNotSupported);
    CHECK(s.capacity() == cap);  // nothing changed
    CHECK(s.freq() == 48000);
}

TEST_CASE("audio: input frames decode to stereo s16; 8-bit is unsigned") {
    const u8 st16[4] = {0x34, 0x12, 0xFF, 0xFF};
    CHECK(au::decode_frame(st16, 16, 2) == au::Frame{0x1234, -1});
    CHECK(au::decode_frame(st16, 16, 1) == au::Frame{0x1234, 0x1234});
    const u8 b[2] = {0x80, 0xFF};
    CHECK(au::decode_frame(b, 8, 2) == au::Frame{0, 32512});
    const u8 lo[1] = {0x00};
    CHECK(au::decode_frame(lo, 8, 1) == au::Frame{-32768, -32768});
}

TEST_CASE("audio: ring size and prefill follow audsrv_set_format") {
    au::Stream s;  // audsrv_init's default: 48000 Hz 16-bit stereo
    // feed = (512 * 48000 / 48000) << 2 = 2048; ring 10 feeds. audsrv_set_format: writepos 0,
    // readpos (5 * feed) & ~3, so available = readpos and queued = ring - readpos.
    CHECK(s.capacity() == 20480u);
    CHECK(s.queued() == 10240u);
    CHECK(s.available() == 10240u);
    REQUIRE(s.set_format(22050, 16, 2) == 0);
    CHECK(s.capacity() == 9400u);  // (512 * 22050 / 48000 = 235) << 2 = 940
    CHECK(s.queued() == 4700u);
    REQUIRE(s.set_format(22050, 16, 1) == 0);
    CHECK(s.capacity() == 4700u);   // 235 << 1
    CHECK(s.available() == 2348u);  // readpos = 2350 & ~3
    CHECK(s.queued() == 2352u);     // 4700 - 2348
    REQUIRE(s.set_format(11025, 8, 1) == 0);
    CHECK(s.capacity() == 1170u);   // 117
    CHECK(s.available() == 584u);   // 585 & ~3
    CHECK(s.queued() == 586u);
    CHECK(s.available() + s.queued() == s.capacity());
}

TEST_CASE("audio: play_audio takes what is available") {
    au::Stream s;
    std::vector<u8> big(30000, 0x11);
    CHECK(s.write(big.data(), 3000) == 3000u);
    CHECK(s.queued() == 13240u);
    CHECK(s.write(big.data(), static_cast<u32>(big.size())) == 20480u - 13240u);
    CHECK(s.available() == 0u);
    CHECK(s.write(big.data(), 4) == 0u);
}

TEST_CASE("audio: 48 kHz 16-bit stereo passes through sample for sample") {
    au::Stream s;
    drain_prefill(s);
    CHECK(s.queued() == 0u);
    std::vector<int> v;
    for (int i = 0; i < 512; ++i) {
        v.push_back(i * 3 - 700);
        v.push_back(-i * 5);
    }
    const std::vector<u8> bytes = s16_frames(v);
    REQUIRE(s.write(bytes.data(), static_cast<u32>(bytes.size())) == 2048u);
    au::Frame out[au::kPeriodFrames];
    CHECK(s.frames_needed() == 512u);
    CHECK_FALSE(s.period(out));
    for (int i = 0; i < 512; ++i) {
        CAPTURE(i);
        CHECK(out[i].l == i * 3 - 700);
        CHECK(out[i].r == -i * 5);
    }
    CHECK(s.queued() == 0u);
}

TEST_CASE("audio: 22050 Hz mono is held sample by sample and consumed at exactly 22050 frames/s") {
    au::Stream s;
    REQUIRE(s.set_format(22050, 16, 1) == 0);
    const u64 prefill = s.queued() / 2;  // (4700 - 2348) / 2 = 1176 frames of silence
    CHECK(prefill == 1176u);
    const u64 d = drain_prefill(s);
    const u64 left = s.queued() / 2;  // prefill frames the drained periods did not consume
    // Output frame k since set_format holds input frame floor(k * 22050 / 48000).
    auto held = [](u64 k) { return k * 22050 / 48000; };
    CHECK(prefill - left == held(d * 512));
    // A ramp after the prefill: input frame n of the ramp has the value n % 30000.
    u64 written = 0;
    au::Frame out[au::kPeriodFrames];
    const u64 periods = 375;  // 192000 output frames = 4 s
    for (u64 p = 0; p < periods; ++p) {
        while (s.available() >= 2) {
            const std::vector<u8> b = s16_frames({static_cast<int>(written % 30000)});
            REQUIRE(s.write(b.data(), 2) == 2u);
            ++written;
        }
        REQUIRE_FALSE(s.period(out));
        for (u32 i = 0; i < au::kPeriodFrames; ++i) {
            const u64 in = held((d + p) * 512 + i);  // since set_format
            const int want = in < prefill ? 0 : static_cast<int>((in - prefill) % 30000);
            if (out[i].l != want || out[i].r != want) {
                CAPTURE(p);
                CAPTURE(i);
                CHECK(out[i].l == want);
                CHECK(out[i].r == want);
                return;
            }
        }
    }
    // Consumed since set_format: exactly floor(output frames * 22050 / 48000); the 375 ramp
    // periods alone consumed 4 s = 88200 frames (give or take the phase of one frame).
    const u64 consumed = prefill + written - s.queued() / 2;
    CHECK(consumed == held((d + periods) * 512));
    const u64 ramp_part = held((d + periods) * 512) - held(d * 512);
    CHECK((ramp_part == 88200u || ramp_part == 88199u || ramp_part == 88201u));
}

TEST_CASE("audio: an underrun plays what is there, then silence, and is counted per period") {
    au::Stream s;
    drain_prefill(s);
    std::vector<int> v(200, 1000);  // 100 stereo frames
    const std::vector<u8> b = s16_frames(v);
    REQUIRE(s.write(b.data(), static_cast<u32>(b.size())) == 400u);
    au::Frame out[au::kPeriodFrames];
    CHECK(s.period(out));  // 100 < 512 frames
    for (u32 i = 0; i < au::kPeriodFrames; ++i) {
        CAPTURE(i);
        CHECK(out[i] == (i < 100 ? au::Frame{1000, 1000} : au::Frame{}));
    }
    CHECK(s.queued() == 0u);
    CHECK(s.period(out));  // empty: still an underrun
    for (const au::Frame& f : out) CHECK(f == au::Frame{});
    // Exactly enough is not an underrun.
    std::vector<int> full(1024, -5);
    const std::vector<u8> fb = s16_frames(full);
    REQUIRE(s.write(fb.data(), static_cast<u32>(fb.size())) == 2048u);
    CHECK_FALSE(s.period(out));
    // 22050 Hz: a period needs the frame its last output holds, which may be one past the frames
    // it consumes (the next period starts on it).
    REQUIRE(s.set_format(22050, 16, 2) == 0);
    drain_prefill(s);
    const u32 need = s.frames_needed();
    CHECK((need == 235u || need == 236u));
    const u32 have = s.queued() / 4;  // prefill left over: fewer than `need` frames
    REQUIRE(have < need);
    std::vector<int> part(2 * (need - 1 - have), 7);
    const std::vector<u8> pb = s16_frames(part);
    REQUIRE(s.write(pb.data(), static_cast<u32>(pb.size())) == pb.size());
    CHECK(s.period(out));
    CHECK(out[au::kPeriodFrames - 1] == au::Frame{});
}

TEST_CASE("audio: the volume scales linearly in SPU2 units, 0x3FFF is unity, 0 mutes") {
    au::Stream s;
    drain_prefill(s);
    CHECK(s.volume() == 0x3FFFu);  // audsrv.c's core1_volume = MAX_VOLUME
    std::vector<int> v(1024, 30000);
    const std::vector<u8> b = s16_frames(v);
    au::Frame out[au::kPeriodFrames];
    REQUIRE(s.write(b.data(), 2048) == 2048u);
    CHECK_FALSE(s.period(out));
    CHECK(out[0] == au::Frame{30000, 30000});
    // audsrv_set_volume(50) on the EE sends vol_values[12] = 0x0BC2: 30000 * 3010 / 16383.
    s.set_volume(0x0BC2);
    REQUIRE(s.write(b.data(), 2048) == 2048u);
    CHECK_FALSE(s.period(out));
    CHECK(out[0] == au::Frame{5511, 5511});
    CHECK(out[511] == au::Frame{5511, 5511});
    s.set_volume(0x2000);  // half of 0x3FFF (rounded up): 30000 * 8192 / 16383 = 15000
    REQUIRE(s.write(b.data(), 2048) == 2048u);
    CHECK_FALSE(s.period(out));
    CHECK(out[0] == au::Frame{15000, 15000});
    s.set_volume(0);
    REQUIRE(s.write(b.data(), 2048) == 2048u);
    CHECK_FALSE(s.period(out));
    CHECK(out[511] == au::Frame{});
}
