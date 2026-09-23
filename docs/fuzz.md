# Translator-vs-interpreter differential fuzzer (M1.8)

`recomp_fuzz` (tools/fuzz/, design in DECISIONS.md #17) checks that the translator and the
fallback interpreter agree. Parity is by construction for the arithmetic, because both call
the `ps2::ops` helpers. It is not by construction for the emitter's control flow, delay slots,
hand-overs, cycle accounting, register/lane plumbing or flag plumbing. The fuzzer tests those.

## What a case is

- **Code**: a short guest function built only from valid encodings found by enumerating the
  decoder (`src/lift/r5900/r5900_table.inc`). Operand fields are randomized per `Form` and
  re-decoded, so every emitted word decodes to the intended op. The case contains:
  - integer, 64-bit, shift, mult/div (both pipelines) and MMI instructions;
  - COP1, COP2 macro mode, and the modelled COP0 registers including the performance counters;
  - EI/DI, SYNC/PREF/CACHE, and traps;
  - loads and stores into a RAM window (KUSEG/KSEG0/KSEG1 aliases, negative offsets), the
    scratchpad, and VU0 data/micro memory through the MMIO table;
  - forward branches of every kind (likely, AL, BC1x, BC2x) with their delay slots, J/JAL
    inside the case, JR/JALR through a register;
  - loops closed by bne/bnel/bgtz/bgtzl, bounded by a reserved counter register.

  Rare hand-over and stop forms are also included: TLB ops, unmodelled COP0 registers,
  CTC2 to CMSAR1/FBRST, VCALLMS(R) (including in delay slots), BC0x, and narrow stores to the
  exit port. A case ends in a single `break`, or in a word store to the debug exit port.
  Half of the cases are lifted with extra inventory block starts (item starts, JR targets,
  loop tails), as the profile loop would feed them to stage 3. SYSCALL and ERET are
  excluded: the kernel HLE keeps process-wide state.
- **State**: every architectural `Ctx` field is randomized, and so are an 8 KB RAM data window,
  the scratchpad and VU0 memory. Values are biased toward edge cases: 0, ±1, INT_MIN/INT_MAX,
  float ±0/±1, ±FLT_MAX, exponent-0 (denormal-looking) and exponent-0xFF bit patterns, and
  small integers.

## How a batch runs

1. N cases are placed at 4 KB slots from 0x00100000, then lifted (stage 3) and emitted
   (stage 4) exactly as `recomp build` does.
2. The emitted TUs are compiled with `cmake/game.cmake`'s flags (`-O2 -fno-strict-aliasing
   -ffp-contract=off -frounding-math -fno-fast-math -msse4.1 ...`, plus `-fPIC -fno-gnu-unique`)
   into one shared object, in unity bundles of 100 functions and 3 compiler processes. The
   headers come from a snapshot taken when `recomp_fuzz` was linked, and each batch reports its
   `sizeof(Ctx)` and `kAbiVersion`, which must match the fuzzer's.
3. The shared object is dlopened by the fuzzer, which links the runtime and interpreter.
4. Each case runs twice from its state:
   - `rt::run(table, translate=true)`: translated code, the dispatcher and hand-overs;
   - `rt::run(table, translate=false)`: the interpreter alone.
5. The two runs are compared on every `Ctx` field (except the pointers), including `cycles`,
   `exit_code`, `pc`, the perf counters and all VU memories, and on the RAM window and the
   scratchpad. After each batch the full 32 MB RAM is compared as well.
6. Two more conditions fail a run: a compiler warning in generated code (game.cmake treats
   one as an emitter bug), and a hang, meaning no exit within 20 s.
7. A mismatch is minimized by delta debugging over the case's items, with one compile per
   round. The state is then zeroed field by field. The result is written as a `.case` file.

## Running it

    recomp_fuzz --seed S --batches B --per-batch N --out <dir> [--jobs 3] [--no-minimize] [--index I] [--start-batch K] [--verbose]
    recomp_fuzz --replay tests/unit/fuzz_regress --out <dir> [--verbose] [--rewrite]

`make check` runs two ctests:

- `fuzz_regress`: replays every case in `tests/unit/fuzz_regress/`.
- `fuzz_smoke`: 1 batch × 500 cases, seed 20260922.

Both run under the check build (clang ASan/UBSan), so the interpreter side also runs
sanitized on random inputs. A minimized case lands in `<out>/cases/`. To keep it as a
regression, copy it into `tests/unit/fuzz_regress/` and write the reason into its header.

## Acceptance run

Seed 1000, batches 0-499 x 2000 cases (case ids `seed 1000 batch 0..499 index 0..1999`), release
build `build/t29/linux-release`, 3 compiler processes, `recomp-build` container (shared 6-CPU VM,
other builds running), tree = HEAD 63e1928 + uncommitted working tree (diff sha256 prefix
58496ebdf1824734; runs/fuzz-accept-provenance.txt), 2026-09-23:

    recomp_fuzz: seed 1000 batches 500 per-batch 2000: 1000000 sequences (27671564 instructions,
    353 distinct ops of 355), 0 diffs, 13433.7 s (compile 13317.0 s, run 91.8 s),
    74.4 sequences/s, translated cycles 95.2%
    FUZZ_OK

- **1,000,000 sequences, 0 differences, 0 generated-code warnings, 0 hangs**, full-RAM check clean
  after every batch. The two ops never generated are SYSCALL and ERET (excluded by design).
- 95.2% of the cycles of the translated runs ran in translated code (the rest are the hand-over /
  interpreter-until-next-block-start paths, which are exactly what should also be compared).
- The run is compile-bound: 99% of the time is g++ -O2 on the emitted code; running 2,000 cases
  both ways takes ~0.2 s.
- Also clean before it: 50k cases (seed 100, discovery), 20k cases (seed 300) under the check build
  (clang ASan/UBSan: no sanitizer report from the interpreter or the runtime), and a first
  acceptance attempt whose batches 0-233 (468,000 cases) were clean before it was stopped (below).

The first acceptance attempt was invalidated from batch 234 on: a concurrent edit appended a field
to `Ctx` (runtime ABI change) while it ran, and batches compiled after that disagreed with the
fuzzer binary's own layout. All 7 minimized "differences" replay clean on a consistent binary. The
harness now compiles batches against a header snapshot taken when the fuzzer is linked, and checks
`sizeof(Ctx)` / `kAbiVersion` of every loaded batch (DECISIONS #17).

Throughput note: `--start-batch K` resumes a run exactly (cases are keyed by seed/batch/index); a
detached container (`docker compose run -d`) keeps a long run alive across agent sessions.

## Divergences found and fixed

| # | minimized case | root cause | fix | regression |
|---|---|---|---|---|
| 1 | `tltiu $t0, 0`, `tltu $t0, $zero`, `tgeiu $t0, 0` (and `tgeu $t0, $zero`) | not a semantic divergence: `trap_cond` rendered unsigned compares against 0 (`x < 0ull`, `x >= 0ull`), a -Wtype-limits warning under game.cmake's -Wextra, i.e. an emitter bug report | src/emit/emit.cpp `trap_cond`: TGEIU/TLTIU with imm 0 and TGEU/TLTU with rt = $zero fold to true/false (semantics unchanged) | tests/unit/fuzz_regress/emit_trap_unsigned_zero_{a,b}.case (replay fails on any generated-code warning; both fail on the old emitter) |

No case where translated code and the interpreter computed different state was found in 1.5M+
generated sequences. The fuzzer's sensitivity was checked by injecting an emitter bug (a not-taken
branch-likely charging its annulled slot's cycle): it was caught in 30 of 60 cases and minimized
to `bgtzl $t2, +1; nop; break` with an all-zero state in ~20 s; the injection was reverted.

## Not covered

- SYSCALL and the kernel HLE, ERET, interrupts, and MMIO devices other than VU memory and
  the exit port.
- Self-modifying code, and calls between different functions.
- Branches in delay slots: the lifter refuses these by design (DECISIONS #15), so no
  translation exists to compare.
- Timing is compared only as the model's cycle estimate. Real hardware timing is not modelled.
