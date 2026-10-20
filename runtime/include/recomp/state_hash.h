// `--deterministic` state hashing (M2.5, DECISIONS.md #26).
//
// What is hashed is defined in one place, platforms/ps2/include/ps2/state_hash.h (Ctx fields, EE
// RAM, scratchpad, GS register file, VU memories, all little-endian). This module runs two hashes
// over that byte stream plus the guest's stdout:
//
//   * per frame, at each VBLANK start (ps2::events_set_frame_hook: the first safe point at or
//     after it, before --frames is applied and before any interrupt is delivered): Hash64 of
//     the state, the number of stdout bytes so far and Hash64 of those bytes;
//   * once at exit (after the dispatch loop returned and the SIO line buffer was flushed):
//     SHA-256 (src/common/sha256.h) of the state and of the whole stdout.
//
// Hash64 is XXH64 with seed 0 (the public xxHash64 algorithm; own implementation, checked against
// published test vectors in tests/unit/state_hash_test.cpp). It is fast enough to run over 32 MB
// every frame; SHA-256 is used where the value leaves the machine as the final fingerprint.
//
// "stdout" is every byte that reaches the SIO sink (ps2/mmio.h: SIO TX and the HLE IOP's console
// writes; complete lines, plus the partial line flushed at exit). The recorder tees it: the bytes
// still go to the process's stdout unchanged.
//
// hash.json (write_json) is byte-for-byte deterministic: fixed key order, integers in decimal,
// hashes in lowercase hex, "\n" line ends, one frame per line, written in binary mode. Nothing
// in it depends on the host (no paths, no pointers, no time, no locale), so two runs, and a Linux
// and a Windows build of the same title in the same mode, write identical files when the guest
// behaved identically.
//
// Which runs must agree: every run of one binary in one mode (interpreter or translated) with the
// same options and the same host: directory contents. Since M4.5 (DECISIONS.md #61) translated
// code also reads devices and takes events (interrupts, the per-field records, the --frames stop)
// at the interpreter's instruction, so both modes of one build are expected to write the same
// hash.json apart from its "mode" (tests/e2e/clock_modes.cmake requires it; until M4.5 they
// differed, #20).
#pragma once
#include <cstddef>
#include <string>
#include <vector>

#include "common/sha256.h"
#include "common/types.h"
#include "recomp/ctx.h"

namespace recomp::rt {

/// XXH64 (seed 0) over a byte stream fed in any chunks.
class Hash64 {
public:
    Hash64() { reset(); }
    void reset();
    void update(const void* data, std::size_t len);
    /// The digest of everything fed so far; does not change the state (more can be fed after).
    u64 digest() const;
    static u64 hash(const void* data, std::size_t len);

private:
    u64 v_[4];
    u8 buf_[32];
    std::size_t buf_len_;
    u64 total_;
};

/// One per-frame record.
struct FrameHash {
    u64 frame = 0;         // VBLANK start number (1-based)
    u64 cycle = 0;         // Ctx::cycles when it was observed
    u64 state = 0;         // Hash64 of the serialized state
    u64 stdout_bytes = 0;  // stdout bytes so far
    u64 stdout_hash = 0;   // Hash64 of those bytes
};

/// Hash64 of ps2::state_serialize(ctx).
u64 state_hash64(const Ctx* ctx);
/// SHA-256 (lowercase hex) of ps2::state_serialize(ctx).
std::string state_sha256(const Ctx* ctx);

/// Collects the frame records and the final hashes of one run. attach() installs the frame hook
/// and the stdout tee (process-wide: one recorder at a time); detach() removes both.
class StateRecorder {
public:
    /// `mode` is written to hash.json ("interp" / "translated").
    explicit StateRecorder(std::string mode);
    ~StateRecorder();
    StateRecorder(const StateRecorder&) = delete;
    StateRecorder& operator=(const StateRecorder&) = delete;

    void attach();
    void detach();

    /// The frame hook's work (public for tests): one record per VBLANK start first..last, all
    /// with the state as it is now.
    void on_frames(const Ctx* ctx, u64 first, u64 last);
    /// The stdout tee's work (public for tests).
    void on_stdout(const char* bytes, std::size_t len);
    /// Final record; call after the guest stopped and stdout was flushed.
    void finish(const Ctx* ctx);

    const std::vector<FrameHash>& frames() const { return frames_; }
    const std::string& final_state_sha256() const { return final_state_sha_; }
    const std::string& final_stdout_sha256() const { return final_stdout_sha_; }

    /// hash.json text (see the file comment).
    std::string json() const;
    /// Writes json() to `path` in binary mode. False when the file cannot be written.
    bool write_json(const char* path) const;

private:
    std::string mode_;
    std::vector<FrameHash> frames_;
    Hash64 stdout64_;
    ps2::Sha256 stdout_sha_;
    u64 stdout_bytes_ = 0;
    bool finished_ = false;
    u64 final_frame_ = 0;
    u64 final_cycle_ = 0;
    int final_exit_ = 0;
    std::string final_state_sha_;
    std::string final_stdout_sha_;
    bool attached_ = false;
};

}  // namespace recomp::rt
