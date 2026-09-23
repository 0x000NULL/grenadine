// The guest program image embedded in a generated game binary (stage 5 link emits it as a
// constant table). Part of the runtime ABI (recomp/abi.h).
#pragma once
#include "common/types.h"

namespace recomp::rt {

/// One PT_LOAD segment. `bytes` holds `filesz` bytes copied to guest `vaddr`; the remaining
/// `memsz - filesz` bytes are zero-filled.
struct EmbeddedSegment {
    u32 vaddr;
    u32 memsz;
    u32 filesz;
    const u8* bytes;
};

struct EmbeddedImage {
    /// Guest entry point (ELF e_entry).
    u32 entry;
    u32 segment_count;
    const EmbeddedSegment* segments;
    /// Display title; never printed to stdout.
    const char* title;
    /// kAbiVersion the image was generated against. main_stub refuses a mismatch.
    unsigned abi_version;
};

}  // namespace recomp::rt

// Provided by generated code; never defined in the runtime library.
extern "C" {
extern const recomp::rt::EmbeddedImage g_recomp_image;
}
