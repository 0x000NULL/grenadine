// Stage 2: discover. Builds the code inventory (functions, basic blocks, indirect-jump targets)
// for an Image from, in priority order, the symbol table, static analysis (recursive descent from
// the entry point and every call target, then a prologue heuristic over the leftover executable
// bytes) and the trace a previous profile round recorded (stage 6). The result merges with the
// prior round's inventory so the profile loop is monotone: nothing already discovered is lost.
//
// What static analysis does per function (R5900 only at M0):
//   - follows fall-through, both edges of conditional branches (likely or not), J targets;
//   - JAL / BAL targets become new function roots ("fn_%08x" when nothing names them);
//   - `jr $ra` (+ delay slot) ends the function's path, as does the end of the segment and
//     Op::Invalid (the invalid word ends its block and no successor is followed);
//   - `jalr` / `jr <reg>` targets are unknown. A `jr` through a compiler-generated jump table is
//     resolved by the heuristic documented in discover.cpp (constant-tracking `lui/addiu` base +
//     `sll 2` index + `lw`, entries read while they point into the site's segment); everything
//     else waits for the profile trace, whose indirect_misses land in indirect_targets;
//   - blocks split at every branch/jump target and after every control-flow instruction plus its
//     delay slot (branch-likely included); a branch in a delay slot is not followed (the lifter
//     rejects it);
//   - overlapping functions are truncated at the later entry; `end` is exclusive.
#pragma once
#include <string>

#include "discover/inventory.h"
#include "ingest/ingest.h"
#include "recomp/trace.h"

namespace recomp {

/// Discovers code in `image`. `prior` (may be null) seeds every function it lists and is merged
/// into the result; `trace` (may be null) seeds every interpreter entry / indirect miss: pcs
/// inside a known function become blocks of it, others become functions with source Trace.
/// Never aborts on bad code.
Inventory discover(const Image& image, const Inventory* prior, const rt::Trace* trace);

/// One line: "functions=N (symtab=a static=b trace=c) blocks=M indirect_targets=K vu_programs=V".
std::string discover_summary(const Inventory& inv);

}  // namespace recomp
