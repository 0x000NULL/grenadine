// Stage 3 IR: a discovered function as basic blocks of decoded guest instructions.
//
// This is deliberately a *decoded form*, not an optimizer IR: one IrInst per guest instruction,
// carrying the full r5900::Decoded record so stage 4 (emit) can render literal per-instruction
// semantics that mirror the fallback interpreter exactly. The lift only adds what the emitter
// cannot see from one word: block boundaries, the terminator class, static targets and the
// delay-slot pairing.
//
// Contract with the runtime (recomp/dispatch.h): a translated function runs from its entry until
// it returns with ctx->pc set. Every IrBlock ends in a Term that says how control leaves it.
#pragma once
#include <string>
#include <vector>

#include "common/types.h"
#include "lift/r5900/decode.h"

namespace recomp::ir {

/// How control leaves a block. `target` / `fallthrough` on IrBlock give the static successors.
enum class Term : u8 {
    Fallthrough,    // no terminator: runs straight into `fallthrough` (the next block start)
    Branch,         // conditional branch: taken -> target, else fallthrough (= branch pc + 8)
    BranchLikely,   // as Branch, but the delay slot is annulled when not taken
    Jump,           // J: target static, no fallthrough
    JumpIndirect,   // JR rs (rs != $ra): dynamic target, no fallthrough
    Call,           // JAL: target static, $ra <- fallthrough (= jal pc + 8)
    CallIndirect,   // JALR: dynamic target, rd <- fallthrough
    Return,         // JR $ra: dynamic target, no fallthrough
    Syscall,        // SYSCALL / BREAK: control returns to the dispatcher with pc = fallthrough
    Trap,           // TGE..TNEI: conditional exception, otherwise fallthrough (= target)
    Unimplemented,  // instruction at `target` is not translated (COP1/COP2/MMI/ERET): hand the
                    // interpreter control at that pc
    Invalid,        // Op::Invalid at `target`: the interpreter raises the reserved-instruction
                    // exception there
};

struct IrInst {
    u32 pc = 0;
    u32 word = 0;
    r5900::Decoded d;
    bool in_delay_slot = false;
};

/// A basic block: [start, end) covers every instruction in `insts`, in address order. A block
/// that ends in a delay-slot terminator holds the terminator second-to-last and the slot last
/// (flagged in_delay_slot). `target` is the static successor when the terminator has one
/// (Branch/BranchLikely/Jump/Call), the trapping instruction's pc for Trap/Unimplemented/
/// Invalid, and 0 otherwise. `fallthrough` is the next pc when translated code can continue
/// past the terminator (Fallthrough, Branch not taken, Call/CallIndirect return address,
/// Syscall, Trap) and 0 when it cannot.
struct IrBlock {
    u32 start = 0;
    u32 end = 0;
    std::vector<IrInst> insts;
    Term term = Term::Fallthrough;
    u32 target = 0;
    u32 fallthrough = 0;
    bool has_delay_slot = false;
};

struct IrFunction {
    u32 entry = 0;
    u32 end = 0;
    std::string name;
    std::vector<IrBlock> blocks;  // sorted by start, contiguous, covering [entry, end)
    bool liftable = true;         // false: `reason` says why the emitter must skip this function
    std::string reason;
    u32 cycle_estimate = 0;       // sum of cycles() over every instruction
};

/// What the lift needs from the stage-2 inventory. The caller adapts this from
/// recomp::Function; `blocks` are sorted basic-block starts in [entry, end). An empty list
/// makes the lift compute the splits itself.
struct LiftInput {
    u32 entry = 0;
    u32 end = 0;
    std::string name;
    std::vector<u32> blocks;
};

struct LiftOptions {
    bool strict = false;  // the CLI exits non-zero on a non-liftable function
};

}  // namespace recomp::ir
