// Stage 3 for the R5900: one discovered function -> ir::IrFunction.
//
// Rules (see ir.h for the block/terminator contract):
//  - Words come from the executable segment that contains [entry, end). Bytes past a segment's
//    filesz read as zero (nop). A function outside executable memory is not liftable.
//  - Block starts are the input's `blocks` (all must lie in [entry, end)) plus the entry, plus a
//    split after every terminator (control flow + its delay slot, syscall/break, trap, and any
//    instruction the emitter does not translate), plus every static branch/jump target inside
//    the function. So an empty `blocks` list yields a consistent split on its own.
//  - Terminators by Group/Op: Branch -> Branch, BranchLikely -> BranchLikely, J -> Jump,
//    JAL -> Call, JR $ra -> Return, JR other -> JumpIndirect, JALR -> CallIndirect,
//    SYSCALL/BREAK -> Syscall, TGE..TNEI -> Trap, VCALLMS/VCALLMSR (VU0 micro mode, M5) and
//    ERET -> Unimplemented at that pc, Op::Invalid -> Invalid at that pc. Cache/Nop/Cop0
//    transfers, the whole integer ISA (incl. the pipeline-1 MULT1/DIV1 family and MMI), COP1
//    (M1.5) and COP2 macro mode (M1.7; BC1x/BC2x are ordinary Branch/BranchLikely
//    terminators) are ordinary instructions.
//  - A delay slot holding a control-flow instruction makes the function not liftable
//    (pipeline stage 4: branch-in-delay-slot is a hard error). A delay slot holding an
//    untranslated instruction (VCALLMS/Invalid/syscall/trap) turns the terminator into
//    Unimplemented/Invalid at the *branch* pc so the interpreter executes the pair.
#pragma once
#include <string>

#include "ingest/ingest.h"
#include "lift/ir.h"

namespace recomp::r5900 {

/// Lifts one function. Never aborts: problems set IrFunction::liftable = false with a reason.
ir::IrFunction lift(const Image& image, const ir::LiftInput& in, const ir::LiftOptions& opts);

/// Deterministic, readable dump: a function header, then per block a header line with the
/// terminator and successors, then one line per instruction `pc: word mnemonic operands`.
std::string ir_to_text(const ir::IrFunction& fn);

}  // namespace recomp::r5900
