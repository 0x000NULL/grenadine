# ps2autotests baseline (M1.1, 2026-09-22)

Where the recompiler stands on the 24 EE cpu tests of ps2autotests (TARGETS.md #1, submodule
`third_party/ps2autotests` at `97469ffbed8631277b94e28d01dabd702aa97ef3`) before any kernel HLE
exists. It measures the starting point, not a pass rate. The work list for M1.2 is the ordered
syscall list further down.

## Inputs

`tests/elf/bin/autotests/<group>/<test>.elf` plus the real-hardware `<test>.expected` next to it.
Both come from `make elf` (`tests/elf/autotests.mk`, DECISIONS.md #11):

- **own-build** (11): built from upstream source with today's ps2dev image (ee-gcc 15.2.0,
  binutils 2.45.1, current ps2sdk crt0/libkernel/libcglue). Listed in `SHA256SUMS`.
- **upstream-prebuilt** (13): the upstream ELF committed next to the source, copied byte for
  byte (ee-gcc 3.2.2 and the ps2sdk of 2015-2018). Listed in `SHA256SUMS.upstream`. They are
  used only because the source no longer assembles with binutils 2.45 / gcc 15. Our own build
  is preferred as soon as a test builds.

| group/test | why it does not build with today's toolchain |
|---|---|
| ee/branchdelay | `jalr $t0, $t0` (rd == rs, a deliberate hardware probe) is rejected by gas |
| ee/muldiv | 3-operand `div1/divu1 rd,rs,rt` macro form is no longer accepted |
| ee_cop0/performance | deliberately out-of-range `mfpc/mtpc/mfps/mtps` register numbers |
| ee_fpu/arithmetic, compare, convert, muldiv, sqrt | `$t6` scratch register (no such n32 name) |
| ee_fpu/branch | `$t6` / `$t7` |
| ee_fpu/transfer | `$t6`, plus C++17 narrowing errors in its tables |
| ee_simd/funnel | `$t6` / `$t7` |
| vu0_macro/integer, transfer | bare `vi01` VU register names (gas wants `$vi1`), `$t0` / `$t6` |

Reproducibility: two clean `make elf` runs (`autotests-clean` first) produced identical
`SHA256SUMS` and `SHA256SUMS.upstream`, and `sha256sum -c` passed on all 48 entries inside
`recomp-ps2dev`. The `.expected` files are the upstream LF blobs (a Windows checkout of the
submodule has CRLF, and the copy step strips CRs). All ELFs are 34-337 KB.

## Method

The tool was built with `cmake --preset linux-release` into `build/t21/linux-release` (ninja
-j3). Each ELF then went through
`recomp build <elf> --platform ps2 --target x86_64-linux --out build/t21/autotests/<group> --rounds 1 --no-package [--no-translate]`,
and the linked binary was run as `timeout 20 <bin> --headless`. Everything ran in one
`recomp-build` container invocation that wrote a TSV.

- **translated**: the default mode. Every liftable function is emitted and compiled.
- **no-translate**: `--no-translate` (image only; 100% interpreter). The run was switched to
  this mode after the first 5 ELFs because a translated build costs about 5 min per ELF (see
  Findings). At M0 both modes stop at the same first syscall: ee/alu was run both ways and
  hit the same `unhandled syscall 60 at pc=0x00100b8c`.

The "recomp build" column shows whether stages 1-5 (ingest, discover, lift, emit, link)
succeeded and produced a binary. `recomp build` itself exits 1 in every case, because the
stage-6 profile run of the guest exits 250 (`recomp: profile round 1: ... exited 250`).
Exit codes come from `platforms/ps2/include/ps2/interp.h`: 250 syscall, 251 break, 252 trap,
253 unimplemented op, 254 fetch fault, 255 invalid.

## Results

| group | test | source | mode | recomp build (stages 1-5) | exit | first blocker (stderr, all lines) | stdout bytes |
|---|---|---|---|---|---|---|---|
| ee | alu | own-build | translated | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee | alu | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee | branch | own-build | translated | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee | lsu | own-build | translated | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee | lsudelay | own-build | translated | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_fpu | branchdelay | own-build | translated | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_fpu | fcr | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_simd | arithmetic | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_simd | compare | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_simd | logic | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_simd | muldiv | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee_simd | shuffle | own-build | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100b8c` = SetupThread | 0 |
| ee | branchdelay | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee | muldiv | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100134` = SetupThread | 0 |
| ee_cop0 | performance | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100134` = SetupThread | 0 |
| ee_fpu | arithmetic | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_fpu | branch | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_fpu | compare | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_fpu | convert | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_fpu | muldiv | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_fpu | sqrt | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_fpu | transfer | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| ee_simd | funnel | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| vu0_macro | integer | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100148` = SetupThread | 0 |
| vu0_macro | transfer | upstream-prebuilt | no-translate | linked | 250 (syscall) | `interp: unhandled syscall 60 at pc=0x00100134` = SetupThread | 0 |

Summary:

- All 24 ELFs ingest, discover, lift, emit and link.
- All 24 stop at the first instruction that needs the kernel: `SetupThread` (0x3c) in crt0
  `_start`, before `main`.
- No test printed anything, and no break, trap, invalid encoding, fetch fault or unimplemented
  mnemonic (MMI / COP1 / COP2) was reached. At M0 the interpreter stops at the first syscall,
  so MMI, FPU and VU0 coverage cannot be measured until M1.2 is done.

## M1.2 work list: EE syscalls, ordered

At M0 every run stops at the first syscall, so the full sequence comes from a static scan.

- **How the scan works.** Every ELF was disassembled with `mips64r5900el-ps2-elf-objdump -d`
  in `recomp-ps2dev`. Each `syscall` was paired with the preceding `li`/`addiu $v1,$zero,N`
  (ps2sdk's convention: negative N is the i-variant, as in pomegranate DECISIONS #15). All
  syscall sites resolved to a constant N.
- **What counts as reachable.** The scan follows direct control flow from the ELF entry point
  (a depth-first walk over `jal`/`j`/branches, in program order) and also walks the `.ctors`
  entries. It does not follow `jalr`/`jr` through registers. So "reachable" means reachable by
  direct control flow from crt0; it includes error paths and does not include
  interrupt-handler bodies.
- **What the order means.** The order is first occurrence in that walk, which approximates
  runtime order. Own-build ELFs are walked first, then upstream-prebuilt ones, in manifest
  order.
- **Consistency across ELFs.** All 11 own-build ELFs give the identical 36-entry sequence. The
  13 upstream prebuilts give 3 distinct sequences of 15, 18 and 22 entries, all subsets of
  the list below plus ExitDeleteThread and ExitThread.
- **Check against the dynamic runs.** Position 1 (SetupThread) is the observed first blocker in
  all 24 dynamic runs.

| # | N | hex | ps2sdk name | used by |
|---|---|---|---|---|
| 1 | 60 | 0x3c | SetupThread | own, upstream |
| 2 | 61 | 0x3d | SetupHeap | own, upstream |
| 3 | 100 | 0x64 | FlushCache | own, upstream |
| 4 | 116 | 0x74 | SetSyscall | own, upstream |
| 5 | 90 | 0x5a | Copy | own, upstream |
| 6 | 91 | 0x5b | GetEntryAddress | own, upstream |
| 7 | 16 | 0x10 | AddIntcHandler | own |
| 8 | 20 | 0x14 | _EnableIntc | own |
| 9 | 64 | 0x40 | CreateSema | own, upstream |
| 10 | 32 | 0x20 | CreateThread | own, upstream |
| 11 | 34 | 0x22 | StartThread | own, upstream |
| 12 | 47 | 0x2f | GetThreadId | own |
| 13 | 41 | 0x29 | ChangeThreadPriority | own |
| 14 | 65 | 0x41 | DeleteSema | own, upstream |
| 15 | 75 | 0x4b | GetOsdConfigParam | own, upstream |
| 16 | 74 | 0x4a | SetOsdConfigParam | own, upstream |
| 17 | 68 | 0x44 | WaitSema | own, upstream |
| 18 | 66 | 0x42 | SignalSema | own, upstream |
| 19 | 62 | 0x3e | EndOfHeap | own, upstream |
| 20 | 69 | 0x45 | PollSema | own |
| 21 | 17 | 0x11 | RemoveIntcHandler | own |
| 22 | 21 | 0x15 | _DisableIntc | own |
| 23 | 127 | 0x7f | GetMemorySize | own, upstream |
| 24 | 130 | 0x82 | _InitTLB | own, upstream |
| 25 | 86 | 0x56 | _SetTLBEntry | own, upstream |
| 26 | 4 | 0x04 | KExit | own, upstream |
| 27 | 23 | 0x17 | _DisableDmac | own |
| 28 | 19 | 0x13 | RemoveDmacHandler | own |
| 29 | 18 | 0x12 | AddDmacHandler | own |
| 30 | 22 | 0x16 | _EnableDmac | own |
| 31 | 122 | 0x7a | SifGetReg | own, upstream |
| 32 | 121 | 0x79 | SifSetReg | own, upstream |
| 33 | -119 | -0x77 | iSifSetDma | own, upstream |
| 34 | 119 | 0x77 | SifSetDma | own, upstream |
| 35 | 120 | 0x78 | SifSetDChain | own |
| 36 | 111 | 0x6f | GetOsdConfigParam2 | own |
| 37 | 36 | 0x24 | ExitDeleteThread | upstream |
| 38 | 35 | 0x23 | ExitThread | upstream |

Syscall stubs that are linked in but not reached by direct control flow. Most are i-variants
and thread calls that SIF/DMAC interrupt handlers and libkernel internals reach through
function pointers, so expect them once handlers run:

| N | hex | ps2sdk name | linked in |
|---|---|---|---|
| -120 | -0x78 | iSifSetDChain | own, upstream |
| -67 | -0x43 | iSignalSema | own, upstream |
| -52 | -0x34 | _iWakeupThread | own, upstream |
| -47 | -0x2f | _iGetThreadId | own |
| -46 | -0x2e | iReleaseWaitThread | own |
| 43 | 0x2b | RotateThreadReadyQueue | own |
| 48 | 0x30 | ReferThreadStatus | own, upstream |
| 51 | 0x33 | WakeupThread | own |
| 55 | 0x37 | SuspendThread | own |

Unimplemented mnemonics hit: none. Every run stopped at syscall 60 first.

## Findings for later milestones

- **Translated build cost.** A translated `recomp build --rounds 1` of one autotest ELF took
  about 5-6 minutes in `recomp-build` at ninja -j3: ee/alu 419 function TUs in about 350 s,
  ee/branch 470 in about 365 s, ee/lsu 393 in 319 s, ee/lsudelay 384 in 304 s,
  ee_fpu/branchdelay 384 in 302 s. Times are measured from emit to the end of link and
  profile. The translated build compiles one `-O2` TU per discovered function, and almost all
  of those functions are statically linked ps2sdk/newlib/libstdc++ code, not the test itself.
  A `--no-translate` build of the same ELF takes 2-3 s.
- **Cost for M1.3 and M1.9.** Translated runs for all 24 tests would cost about 2 h per full
  pass. M1.3 (both modes per test) and M1.9 (profile loop, up to 5 rounds) should plan for
  this, for example with ccache reuse across rounds, fewer/larger TUs, or sharing lifted
  library functions between ELFs.
- **Two library generations.** The own-build and upstream-prebuilt ELFs link different
  crt0/libkernel generations. Both start with SetupThread -> SetupHeap -> FlushCache, but the
  upstream ones end threads through ExitDeleteThread/ExitThread and never install INTC/DMAC
  handlers from crt0. M1.2 has to serve both.
