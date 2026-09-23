// Stage 4: emit. Lifted IR (src/lift/ir.h) -> C++ translation units against the runtime ABI
// (runtime/include/recomp/{ctx,mem,dispatch,image,gen_support}.h, kAbiVersion in abi.h).
//
// Output under <out_dir>/gen/:
//   fn_XXXXXXXX.cpp     one TU per liftable function: `extern "C" void fn_XXXXXXXX(Ctx*)`, one
//                       C++ statement group per guest instruction, one label per basic block.
//   dispatch_table.cpp  `g_recomp_entries`: one Entry per basic-block start of every emitted
//                       function (not just the function entries), sorted by address. Block-level
//                       entries let the dispatcher resume mid-function after an interpreter
//                       excursion, which is what makes the profile loop converge.
//   image.cpp           `g_recomp_image`: the loaded segments as byte arrays, entry, title,
//                       abi_version.
//   manifest.json       what was written (TUs, functions, entries, skipped functions), so the
//                       link stage and the tests can consume the result without globbing.
//
// Generated-code shape (M0, deliberately literal; see emit.cpp for the per-instruction rules):
//   * registers are ctx->gpr[n].d[0] (the low 64 bits); 32-bit results go through the
//     ps2::ops helpers the interpreter uses (sign extension by construction); writes to $zero
//     are dropped at emit time;
//   * memory goes through recomp::rt::mem_read*/mem_write*;
//   * a delay slot runs after its branch's condition, target and link are already computed
//     (the MIPS rule); a not-taken branch-likely skips the slot;
//   * J to a block of the same function is a goto; every other transfer (JAL, JR, JALR, J out
//     of the function, branch out of the function) sets ctx->pc and returns to the dispatcher.
//     No direct C-to-C calls at M0 (a later optimization);
//   * SYSCALL/BREAK, conditional traps that fire, VCALLMS/ERET, invalid words, BCz
//     branches, unmodelled COP0 registers and TLB ops hand over to the interpreter at exactly
//     that pc; the store that hits the debug exit port is followed by an `exited` check so a
//     translated spin loop cannot outlive the guest.
// Functions with liftable == false are skipped (listed in the manifest); that is not an error.
#pragma once
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"
#include "ingest/ingest.h"
#include "lift/ir.h"

namespace recomp::emit {

struct EmitOptions {
    std::filesystem::path out_dir;  // gen/ is created underneath
    std::string title;              // EmbeddedImage::title; image.title when empty
};

struct EmitResult {
    bool ok = false;
    std::string error;
    /// Every file written under <out_dir>/gen, in manifest order (fn_*.cpp sorted by entry,
    /// then dispatch_table.cpp, then image.cpp).
    std::vector<std::filesystem::path> tus;
    /// The dispatch table: (guest address, C symbol) sorted by address.
    std::vector<std::pair<u32, std::string>> entries;
    /// Functions not emitted: (entry, reason).
    std::vector<std::pair<u32, std::string>> skipped;
};

/// Writes the generated sources for `image` and `functions` into `<out_dir>/gen/`. Deterministic:
/// the same inputs produce byte-identical files, and a file that already holds its new text is
/// left untouched (mtime kept, so the next ninja run skips it). Functions are emitted in entry order whatever
/// the order of `functions`; two functions with the same entry are an error.
EmitResult emit(const Image& image, const std::vector<ir::IrFunction>& functions, const EmitOptions& opts);

/// The complete text of one function's TU (what emit() writes to fn_XXXXXXXX.cpp and what the
/// golden test compares). Empty for a function that is not liftable.
std::string emit_function_text(const ir::IrFunction& fn);

/// C symbol of a function's translation: "fn_%08x" of its entry.
std::string function_symbol(u32 entry);

}  // namespace recomp::emit
