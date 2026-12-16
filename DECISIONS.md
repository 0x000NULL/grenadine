# DECISIONS

Append-only log of design decisions. Newest at the bottom. Each entry: date, decision, one-line
rationale. When ps2tek/ps2sdk disagree with the design plan, the discrepancy goes here too.

## 2026-09-22 — M0

1. **Docker container builds, not WSL and not host MinGW.** Ubuntu 24.04 image `recomp-build`
   (gcc-13 release, clang-18 ASan/UBSan check, mingw-w64 cross). Reason: WSL's sudo needs a
   password, host MinGW has no ASan, and the ps2emu pattern already works on this box. Build
   trees live in named volumes so ninja never writes across the bind mount.
2. **No Wine. This Windows 11 host is WIN_RUNNER.** Cross-built `.exe` files are run natively by
   PowerShell on this host. "Unverified on real Windows" never needs to be claimed.
3. **Windows binaries link the mingw runtime statically** (`-static -static-libgcc
   -static-libstdc++`, posix threading model) so zip-and-run is one `.exe` plus data. SDL2 is
   linked statically too when it arrives (M3); `vulkan-1.dll` ships with Windows.
4. **ps2emu vendoring is one-way.** recomp copies tested pieces from ps2emu (now `pomegranate`; own code, no
   upstream LICENSE then; ps2float, disc readers, ELF loader, syscall table, hash, test-ELF runtime).
   recomp reads Play! and PS2Recomp; ps2emu reads no emulator code, so nothing flows back.
   ps2emu's `roms/` folder (retail images) is never referenced.
5. **Day-1 PS2Recomp evaluation: fork viable pending license answer (Q1).** Until Q1 is
   answered PS2Recomp stays reference-only and nothing is copied. Evaluated ran-j/PS2Recomp at
   `75d729ce40d7eed9649fd4bb05628dee520f3d0c` (2026-09-19, GPL-3) with `tools/eval_ps2recomp.sh`,
   which re-runs everything below from a clean clone inside `recomp-build`; clone, builds, generated
   code and logs live only in the `recomp-build` volume (`/work/build/eval-*`).
   Decision matrix:
   (a) builds — clang-18: 0 patched lines, 274/274 targets, 1.4 min. mingw-w64: 1 line changed
   (`ps2xTest/CMakeLists.txt:93`, `"--stack,8388608"` -> `"-Wl,--stack,8388608"`; diff +1/-1 = 2
   counted lines), 271/272 targets clean before the fix, all four `.exe` after it. Cumulative 2 <= 150.
   Both toolchains needed environment, not source: the X11/GL dev packages upstream CI installs
   (raylib/GLFW) and `-DPS2X_ENABLE_FFMPEG=OFF` (libav is optional MPEG decode).
   (b) hello_sym.elf — `ps2_analyzer` + `ps2_recomp` translated 4/4 functions, 0 unhandled
   instructions, 0 decode failures (2 warnings: unresolved JR/JALR in `main`, 293 resumable entries
   promoted); the generated C++ compiled against ps2xRuntime, ran headless (Xvfb + Mesa llvmpipe) and
   matched hello.expected byte-for-byte. Runtime hook: 4 lines in `ps2xRuntime/src/lib/ps2_runtime.cpp`
   (0x1000F180 byte store -> host file, 0x1000FFF0 word store -> `_Exit`). Caveat: `main` exercises
   sb/lw/sw/sd, branches, `jalr` through the function-pointer table and a `jr` switch; the `fp=ok`
   and `dsll=` lines were constant-folded by ee-gcc, so the probe proves control flow, memory and
   MMIO routing, not COP1/MMI translation.
   (c) FPU — host `float` straight through: `FPU_ADD_S(a,b)` is `((float)(a) + (float)(b))`, SQRT
   is `sqrtf`, DIV by zero emits `copysignf(INFINITY, ...)` and sets the DZ flag, RSQRT is
   `1.0f / sqrtf`, MADD is `acc + a*b` as two host ops (not fused — correct). No flush-to-zero, no
   clamp to +-MAX, NaN/Inf propagate per IEEE; no FTZ/DAZ or rounding-mode setup anywhere in the EE
   path (only the VU1 interpreter sets `FE_TOWARDZERO`). Contained: the whole thing is the `FPU_*`
   block of `ps2xRuntime/include/ps2_runtime_macros.h` plus three inlined cases in
   `ps2xRecomp/src/lib/fpu_translator.cpp` (146 lines) — a ~40-line swap-in of ps2float. VU0
   macro mode (`vu_translation_helpers.cpp`, `_mm_*_ps`) has the same gap in its own module.
   (d) GPL-3 — open (Q1). Verdict per matrix: fork viable pending license answer.
   Weighs against a fork even if Q1 says GPL is fine: no EE interpreter — an unresolved `jr`
   target reaches `PS2Runtime::lookupFunction()`, which logs "No exact recompiled function" and
   returns a missing-function stub (the design plan needs the embedded fallback interpreter + PGO loop);
   per-game TOML `stubs`/`skip`/Ghidra maps and `PS2_REGISTER_GAME_OVERRIDE` hooks are the intended
   workflow, the opposite of the no-per-game-configuration rule; `PS2Runtime::initialize()`
   hard-wires a raylib window + audio device (headless needs Xvfb); upstream `ps2x_tests` under
   Linux/clang-18: 190 passed, 0 failed, then the process aborts at test 191
   (`EeScheduler::assertExecutor` assertion) so the suite never completes here; a branch in a delay
   slot is emitted as a comment (silently dropped); generated code writes `ctx->pc` per instruction
   and registers a resumable entry per instruction of any function with an unresolved indirect
   jump (296 entries for 4 functions).
   Static read (ps2xRecomp/src): delay slots are handled correctly (condition evaluated before the
   slot, likely-branches skip the slot when not taken, entry at the slot PC resumes through a
   `label_fallthrough`); JR/JALR: jump-table targets become a local `switch`/`goto`, everything else
   is `runtime->dispatchGuestBranch()`, `jr $ra` is `ctx->pc = target; return`; SYSCALL emits
   `ctx->pc = next; runtime->handleSyscall(rdram, ctx, imm)` (encoded immediate first, `$v1`
   fallback; ~75 numbers in `Kernel/Syscalls/Dispatcher.cpp`, 129 names in `PS2_SYSCALL_LIST`);
   MMI0-3, PMFHL/PMTHL, PLZCW, packed shifts and the pipeline-1 set (MULT1 MULTU1 DIV1 DIVU1 MADD1
   MADDU1 MFHI1 MFLO1 MTHI1 MTLO1) are all present, lanes via SSE intrinsics (CMake sets no
   `-msse4.1`; upstream CI passes it explicitly). Tests: 16 MiniTest files, ~435 cases (decoder,
   codegen, ELF analyzer, memory, kernel, interrupts, IO, VU0/VU1, GS, SIF RPC/DMA, IOP); none checks
   COP1 arithmetic semantics.
   Borrow list — re-derive from ps2tek/ps2sdk, copy nothing while Q1 is open: opcode table shape
   (`instructions.h`: SPECIAL/REGIMM/COP0/COP1/COP2/MMI0-3 enums + PMFHL sub-function enum); MMI
   lane semantics as a per-op truth table (PADDSW/PSUBSW saturation, PPACx/PEXTx/PINTx orderings,
   QFSRV funnel shift, PLZCW); the EE syscall number list and its split into kernel syscalls vs
   library stubs; IOP HLE checklist: recognised module names (sysmem loadcore intrman sifman sifcmd
   sifinit ioman iomanx modload stdio sysclib thbase thevent thsemap thmsgbx timrman vblank secrman
   sio2man xsio2man sio2d padman xpadman mcman xmcman mcserv libsd cdvdman cdvdfsv dev9 usbd usbhdfsd
   udnl fileio poweroff netman ps2ip dbcman dbcm), the import ordinals actually implemented (cdvd 13,
   intrman 6, ioman 2, loadcore 2, stdio 8, sysclib 25, sysmem 8, timrman 21, vblank 6, heaplib 2,
   thbase/thsemap/thevent inside `iop_kernel.cpp`) and the HLE servers MCSERV 0x80000400/0x80000480,
   LIBSD 0x80000701, DBCMAN 0x80001300; test-fixture ideas: mid-function resumable-entry tests,
   jump-table `switch` tests, SIF RPC round-trip fixtures, GS packed-XYZF kick checks.
6. **One vendored test case dropped for legal reasons.** ps2emu's `disc_images_test.cpp` had a
   self-skipping "CHD probe" case that opened a retail image under its `roms/`; it was removed
   during vendoring (rule 2 beats "no deleted tests"). Nothing else in that file changed.
7. **Legal-scan check 4 excludes the tracking files** (CONTRIBUTING/DECISIONS/PLAN/QUESTIONS.md), which
   legitimately name the forbidden `ps2emu/roms/` path in order to forbid it.
8. **Host side uses `gmake`.** GNU make is not on the Git Bash PATH; Strawberry's `gmake` drives
   the same Makefile. All targets forward into the container regardless.
9. **Build parallelism is capped (`JOBS=3` per ninja invocation, at most three concurrent
   builds).** During task 19 two unbounded 6-way builds plus apt inside the 16 GB Docker VM
   OOM-restarted the VM (2026-09-23 00:36 UTC) and killed an unrelated container
   (restarted afterwards). Serializing is cheaper than the blast radius.
10. **Profile on the Linux build; Windows is linked from the converged inventory; Wine is not
    used.** Stage 6 only ever runs an x86_64-linux binary inside `recomp-build`. For
    `--target x86_64-windows`, `recomp build` first links and profiles an x86_64-linux build of
    the same title (own build directory) until the inventory reaches its fixed point, then
    cross-links the `.exe` once from that final emit. The generated code is target-independent,
    so the trace of the Linux build is the trace of the Windows one; running the `.exe` stays a
    WIN_RUNNER (this host) job per #2.

## 2026-09-22 — M1

11. **ps2autotests ELFs are ledgered through a manifest, and built with command-line overrides
    only.** `tools/legal-scan.sh` check 5 now also accepts a tracked `.elf` under
    `tests/elf/bin/autotests/` when its path is a line of `tests/elf/bin/autotests/SHA256SUMS`
    (own builds) or `SHA256SUMS.upstream` (upstream prebuilts, below); the manifests' own sha256s
    are the TARGETS.md #1 row, so one ledger line covers every ELF and every real-hardware
    `.expected` without pasting 48 hashes into the ledger. The submodule
    (`third_party/ps2autotests`, ISC, 97469ff, 2019) is never edited: `tests/elf/autotests.mk`
    copies it to a scratch directory, deletes upstream's prebuilt 2019 `.elf` files from the copy
    and runs upstream's own Makefiles with `EE_PREFIX` (no `ee-` aliases in the image), a
    generated `EE_CC` wrapper that drops `-mno-crt0` (gone from ee-gcc 15) and upstream's 2019
    `crt0-ee.o` (it names `InitKernel`/`_ps2sdk_libc_init`/... which no longer exist; linking it
    with `-nostartfiles` would also skip the `.ctors` that wire printf to the SIF fileio RPC), and
    `EE_LDFLAGS` with the current ps2sdk `-Wl,-zmax-page-size=128`. 11 of the 24 EE cpu tests
    build; the 13 that do not (inline asm the 2019 eabi toolchain accepted and today's n32
    binutils 2.45 rejects: `$t6`/`$t7` register names, `jalr $t0,$t0`, 3-operand `div1`, bare
    `vi01`, out-of-range `mfpc`, plus C++17 narrowing) are recorded in `autotests.mk` and
    `docs/autotests-baseline.md`, not patched. **For those 13 the upstream prebuilt ELF is used
    instead**: upstream commits one next to each test source (the binary that produced the
    real-hardware `.expected`; ISC like the rest of the repo), and `autotests.mk` copies it byte
    for byte out of the pristine submodule into `tests/elf/bin/autotests/<group>/<test>.elf`,
    listed in the separate manifest `SHA256SUMS.upstream` so own builds and upstream binaries
    are never confused. They were built upstream in 2015–2018 with the old ps2dev toolchain
    (`.comment` says ee-gcc 3.2.2) and the ps2sdk of that time (AFL-2.0, statically linked, as
    with our own builds); for each one the ELF and its `.expected` were committed together, and
    later upstream source changes were refactors only (tables moved into `shared.h`). All 13
    are 34–183 KB (cap 8 MB). Our own build is preferred whenever it exists: a test moves from
    `AUTOTESTS_UPSTREAM` to `AUTOTESTS` in `autotests.mk` as soon as it builds with the current
    toolchain, never back. The upstream ELFs link a different crt0/libkernel, so their syscall
    sequence differs from the own builds' (docs/autotests-baseline.md lists both); M1.2's HLE
    has to cover both families. All 24 EE cpu tests (ee, ee_cop0, ee_fpu, ee_simd, vu0_macro)
    are therefore available; `make elf` reproduces both manifests byte for byte.
    Line endings: upstream's `.expected` blobs are LF but a Windows checkout of the submodule
    (core.autocrlf=true) has CRLF in its working tree, so `autotests.mk` strips CRs when copying
    (giving back the upstream blob exactly) and LF-normalises its scratch source copy, so neither
    the manifests nor the ELFs depend on the host's checkout settings (own-build ELF hashes were
    unchanged by the normalisation).
    Check 2 (BIOS-signature heuristic) also excludes `tests/elf/bin/autotests/*.elf`: ps2sdk's
    libcglue embeds the path string `rom:ROMVER` in its rom-info probe (T10K detection for the
    timezone glue), which the heuristic would otherwise flag in every ps2sdk-linked ELF. The
    exclusion covers the whole directory; of the upstream prebuilts none contains any of the
    check-2 signatures (checked when they were added).
    **Amended 2026-09-22 (M1.12): the conformance set is upstream's prebuilt ELF for all 24
    tests; own builds are reproducibility artifacts only.** This reverses "our own build is
    preferred". Once the M1.2 HLE let every test print, the own builds turned out not to be
    faithful conformance inputs: today's n32 ee-gcc keeps a `u128` in two 64-bit GPRs and spills
    it as two halves, so ee/alu, ee_simd/compare, ee_simd/logic and others print stale stack data
    in the upper 64 bits of 128-bit values (the low 64 bits always match; #12 "e2e gate" has the
    alu detail), and ee_fpu/fcr differs only by newlib's `nan` where the 2015 libc printed `NaN`.
    Those differences come from the compiler and libc that built the ELF, not from the recompiler,
    and no recompiler change can remove them. The real-hardware `.expected` files were produced by
    upstream's committed binaries, and every one of the 24 tests has one next to its source
    (verified; 11 of them were previously unused), so those are what conformance runs on.
    `tests/elf/bin/autotests/<group>/<test>.elf` is now the upstream ELF for all 24 (manifest
    `SHA256SUMS.upstream`, 24 ELFs + 24 `.expected`); the 11 tests that still build go to
    `tests/elf/bin/autotests-own/<group>/` with their `.expected` (manifest
    `tests/elf/bin/autotests-own/SHA256SUMS`, byte-identical to the former
    `tests/elf/bin/autotests/SHA256SUMS`, which moved there). `make elf` keeps rebuilding both and
    reproduces both manifests byte for byte, so the own builds still prove the toolchain path and
    stay available for comparison runs (`recomp verify --autotests tests/elf/bin/autotests-own`).
    All 24 upstream ELFs are 33–201 KB, carry `.comment` GCC 3.2.2 and contain none of the check-2
    signatures. Legal-scan check 5 reads each manifest for its own directory; check 2's ELF
    exclusion now covers both directories (the own builds carry libcglue's `rom:ROMVER` string, as
    before). `e2e_autotests_branch` now runs the upstream ee/branch.elf. The M1.2 syscall
    analysis in docs/autotests-baseline.md (both library generations) stays as the historical
    record; the conformance gate (`autotests_interp_gate`, M1.3) now only exercises the upstream
    generation.

12. **M1.2 printf path: the EE kernel, SIF and IOP are HLE'd at the syscall / SIF-protocol level;
    no symbol-level ps2sdk libc accelerator.** printf runs as guest code all the way down
    (newlib vfprintf -> libcglue `_write` -> `fioWrite` -> `sceSifCallRpc` -> the SifSetDma
    syscall). Recognising libc symbols would need per-build signatures (the two ps2sdk
    generations in tests/elf/bin/autotests differ) and would be a per-program rule in disguise;
    the syscall numbers and the sifcmd/sifrpc packet formats are the one interface both
    generations share, so that is the only thing the HLE discriminates on.
    - **Hook.** The interpreter's SYSCALL case calls `ps2::kernel_syscall` (ps2/kernel.h; the
      only interp.cpp change). Handled: `ctx->pc` is whatever runs next (pc + 4, another thread,
      an interrupt handler). Unknown numbers keep the exit-250 stop and log the syscall name.
      Translated code needs nothing: the emitter already ends a block at SYSCALL and hands its
      pc to the interpreter (emit.cpp `Term::Syscall`), so both modes go through one path.
    - **Threads are real** (256-entry table, priorities 0..127, FIFO within a priority,
      strict-priority preemption on synchronous calls and on return from an interrupt; the
      i-variants never switch). Both ps2sdk generations need a second thread: today's
      `InitThread` starts a priority-0 "top" thread and lowers main to 1, and the 2015-era crt0
      runs `main` in thread 2 while the boot thread waits on a semaphore. A switch saves and
      loads the guest register set in Ctx. No host fibers: a switch only happens inside a
      syscall, and at a syscall no translated frame is on the host stack (both the interpreter
      and emitted code return to the dispatcher first). Revisit if M2 timers/alarms need to
      switch anywhere else. Main thread: id 1, priority 0; SetupThread returns stack top -
      0x2A0 (the thread-context reservation, as Play! does), stack -1 = 4 KB below the top of
      RAM; StartThread gives $sp = stack + size - 0x2A0 and $ra = SetupThread's 5th argument
      (ps2sdk passes ExitThread). Semaphore ids start at 1 (ps2sdk's fdman treats <= 0 as
      failure); SignalSema does not check max_count (Play! does not either).
    - **Interrupts.** Only DMAC channel 5 (SIF0 completion) is raised at M1. D_STAT is modelled
      (CIS write-1-to-clear, CIM write-1-to-toggle, ps2tek); the kernel polls CIS & CIM after
      every syscall and, if the running thread has EIE set (or nothing runs), runs the channel's
      handlers: CIS is cleared first, then each handler runs with a0 = channel, a1 = its
      AddDmacHandler arg, $gp as registered, $sp = 0x7E000 and $ra = 0x7F000, a two-instruction
      trampoline (`addiu $v1, $zero, 0x7E00; syscall`) in the EE kernel area (never loaded by a
      user ELF). The private syscall 0x7E00 restores the interrupted registers and Status and
      reschedules. Handlers start with EIE clear; nesting is not modelled. SetupThread sets
      Status.IE|EIE (user threads run with interrupts enabled). INTC handlers are recorded but
      never raised.
    - **IOP.** 2 MB IOP RAM plus the IOP halves of sifcmd and sifrpc: INIT_CMD opt 0 publishes
      the EE receive buffer, opt != 0 is answered with SET_SREG(0, 1), CHANGE_SADDR, SET_SREG,
      BIND/CALL/RDATA answered with RPC_END (a CALL with rmode 0 overwrites the client packet
      and raises nothing), RESET_CMD logged and ignored. SMFLG starts as
      SIFINIT|CMDINIT|BOOTEND (a booted IOP). IOP->EE packets queue until SIF0 is armed
      (SifSetDChain), then extra data and packet are written to EE memory and CIS5 is set; each
      packet consumes the arming, which ps2sdk's handler renews with iSifSetDChain. The IOP
      answers synchronously inside SifSetDma: zero IOP latency, so a SifCallRpc's WaitSema
      never actually blocks (on hardware it does). Deterministic, no wall clock.
      Servers: **fileio 0x80000001** (open "tty*" -> new fd, other names -ENOENT; close 0;
      write to fd 1/2/tty fds -> the same line buffer as SIO TX, then stdout; lseek 0; every
      other function -EIO) and **iopheap 0x80000003** (alloc: bump allocator in IOP RAM at
      0x100000, 256-byte units; free: 0; load: -ENOENT, which is how libcglue's timezone code
      probes "rom:ROMVER" for T10K detection). Unknown command ids, server ids and function
      numbers are logged once to stderr (the backlog). Binding an unknown server answers
      sd = NULL; ps2sdk clients then retry forever, so after 10000 binds of the same unknown id
      the guest stops with exit 248.
    - **Stubs, each logged once:** SetSyscall records (num, address) and the HLE keeps serving
      its own implementation; GetEntryAddress returns a recorded address or 0; Copy is a real
      guest memcpy (ps2sdk copies its kernel patches to 0x74000..0x77FFF; harmless);
      _InitTLB / _SetTLBEntry are no-ops (no TLB model, RAM identity-mapped); FlushCache no-op;
      SifDmaStat -1 (every transfer is complete); Get/SetOsdConfigParam(2) keep a value that
      starts as English, version 1, GMT, 4:3, RGB (version != 0 keeps libcglue off the "early
      Japanese" +540 min timezone path); SetupThread writes argc = 0, argv[0] = NULL.
    - **Exit codes** (ps2/kernel.h): KExit -> its status; 249 deadlock (a thread waits and
      nothing can run or interrupt); 248 RPC livelock; 247 kernel fault (e.g. WaitSema would
      block inside a handler). Every thread dormant or deleted and nothing pending -> exit 0:
      the 2015-era crt0 ends with ExitDeleteThread/ExitThread and never calls Exit (hardware
      idles forever).
    - **State** is process-wide (one guest per process): Ctx layout and kAbiVersion unchanged;
      `kernel_reset()` clears kernel + SIF + IOP (tests).
    - **e2e gate:** `e2e_autotests_muldiv` (upstream prebuilt) and `e2e_autotests_branch`
      (own build), `--no-translate`, in `make check`. Not `e2e_autotests_alu`: the own-built
      alu cannot match its .expected for a toolchain reason, not an HLE one. Under today's n32
      ee-gcc a `u128` is a pair of 64-bit GPRs spilled to the stack, so the upper 64 bits
      the test prints for `rd` come from an uninitialised stack slot (e.g. `ld v1,8(sp)` at
      0x1045c8 in test_addiu reads a slot last written during libc init). The .expected was
      captured from upstream's 2019 build, where `rd` is one 128-bit register whose upper half
      carries over from the previous test. All 90 differing lines of alu differ only in those
      upper 64 bits; the low 64 bits of every line match. ee_simd/compare and ee_simd/logic
      show the same pattern.
13. **VU0 macro mode (M1.7).** COP2 goes through `ps2::ops` COP2 helpers in `r5900_ops.h`, called
    by both the interpreter and emitted code. MAC and status flags live in `ctx->vi[17]` and
    `ctx->vi[16]`; VF0 is the constant `ops::kVf0`, never stored. The VU float unit shares the
    EE-FPU-derived ps2float unchanged because no vu0_macro recording holds a float result;
    re-derive when VU float data exists (M5, tests/vu). Q has no latency in macro mode; interlock
    and BC2 assume VU0 is never running at M1. VCALLMS/VCALLMSR stop with exit 253 and a distinct
    log line until M5. Runtime ABI is now 3 (VU0 state appended to `Ctx`, offsets unchanged).
    Known gap: VU0 memory 0x11000000-0x11004FFF is not yet mapped for EE loads/stores.
14. **Legal-scan check 2 also excludes `platforms/ps2/src/iop/` and `tests/unit/sif_test.cpp`.**
    ps2sdk's libcglue probes `rom:ROMVER` through the IOP heap loader at startup; the HLE answers
    "not found" (there is no ROM, by design) and sif_test asserts exactly that, so the path string
    appears as a literal. No BIOS data is involved.

15. **Hand-overs carry an explicit "interpret from here" request; a branch in a delay slot follows
    the recorded hardware rule (M1.13, M1.14, M1.11).**
    - **Livelock.** Translated ee/muldiv hung at 0x11d5ec with the clock frozen: a `beqzl` whose
      likely slot is `break` sits at a block start, the emitter hands the pair to the interpreter
      at that pc, and the dispatcher found the pc in the entry table and re-entered the same
      function, which handed over again, forever. The profile loop manufactures this shape on its
      own: every hand-over pc is recorded as an interpreter entry, discover turns it into a block
      start, and the next round's table then contains it. Fix: `Ctx::handover` (u32, appended;
      **runtime ABI 4**). Every emitted hand-over is `RECOMP_REQUEST_INTERP(ctx);` (sets it)
      followed by the unchanged `RECOMP_RETURN_TO(ctx, pc);`. `rt::run` checks the flag before any
      lookup: clears it, records the pc as an interpreter entry (not as an indirect miss — nothing
      jumped there indirectly), runs `interp_step` once (one unit: a branch with its slot) and
      then `interp_run_until_known` as before. A two-line form rather than one macro so every
      existing `RECOMP_RETURN_TO(ctx, pc)` expectation of the emitter tests still holds. Rejected:
      "the function returned with pc == its entry, so interpret" (a legitimate `jr` to its own
      entry would be misread) and making `interp_run_until_known` always step once (its contract
      "stop at a table entry" is tested and used as such).
    - **Entry switch `default:`** was `return;` with pc unchanged, which would spin the same way.
      It is now `RECOMP_BAD_ENTRY(ctx, <fn entry>)` -> `rt::gen_bad_entry`: one stderr line
      naming the function and pc, guest stopped with **exit 246** (`rt::kExitBadEntry`). Only a
      dispatch-table bug can reach it (every table entry of a function is one of its cases).
    - **Branch in a delay slot** (undefined in the MIPS architecture, deterministic on the R5900).
      Rows from the real-hardware `.expected` files: four always-taken branches each in the
      previous one's slot, target N sets result N — `beq` x4 -> 2 (ee/branchdelay), `bc1t` x4 -> 4,
      `bc1tl` x4 -> 2 (ee_fpu/branchdelay). Rule (interp.cpp above `step()`): **chain** — the slot
      branch S becomes the pending branch, the instruction the outer branch transfers to runs as
      S's delay slot, then control goes to S's target (the classic pc/next-pc pipeline); except a
      non-likely **BC1F/BC1T in a slot overrides** — it cancels the outer transfer and behaves as
      an ordinary branch at its own pc (slot = S.pc + 4). Row 2 vs row 3 shows the slot branch's
      kind decides, so the class is keyed on the slot instruction. Unrecorded, assumed and pinned
      by interp_test: a not-taken slot branch has no effect (a not-taken likely one annuls its own
      slot, i.e. the first instruction at the outer target); mixed pairs follow the slot
      instruction's class; BC0x/BC2x chain; links are S.pc + 8. A unit (`interp_step`) now runs
      until no transfer is pending; a chain of 4096 branches that never reaches a plain
      instruction stops with exit 253 instead of hanging. The lifter still refuses any function
      with a branch in a slot (the design plan: a hard error for translation, not for execution), so these
      run in the interpreter; `--strict` still makes them fatal. Both branchdelay tests match
      their `.expected` with `--no-translate`.
    - **M1.11.** A BC0x that stops the guest (no CPCOND0) leaves pc at the branch, never in its
      delay slot. The MADD accumulator words are read through one helper, `ops::madd_acc_word(r,
      lane)` (= `r.w[2 * lane]`), by the interpreter and by emitted code alike. ps2/interp.h no
      longer claims COP1/TLB ops stop the guest.

16. **COP0 model with performance counters, EE-visible VU memory, LWR upper word (M1.6, M1.15,
    ee/lsu). Runtime ABI 5.** Every rule below lives in `ps2::ops` (r5900_ops.h) or the MMIO
    table. The interpreter and emitted code call the same functions, so parity holds by
    construction.
    - **LWR.** When the load does not reach bit 31 (address & 3 != 0), rt's bits 63..32 are kept.
      Only the whole-word case (& 3 == 0) sign-extends like LW. Rows from ee/lsu.expected (rt
      before -> after, low dword): L77 `lwr +0` 00001338_00001337 -> 00000000_23456789; L79
      `lwr +1` 00001338_00001337 -> 00001338_00234567; L74 `lwr +1` ffffffff_abcd4321 ->
      ffffffff_ab234567; L80 `lwl +0/lwr +3` -> ffffffff_89001323. LWL always writes bit 31 and
      is always sign-extended (L71, L76, L78), which was already right. LDL/LDR are unaffected.
      The rule is in `ops::lwr_load(word, b, old64)`; the old unit rows used an upper word of all
      ones, which cannot distinguish the two rules, so new rows pin L77/L79.
    - **COP0 access** is `ops::cop0_mfc0(ctx, word, pending)` / `ops::cop0_mtc0(ctx, word, v,
      pending)`. They take the Ctx because Count and the counters are functions of the clock;
      this is the one Ctx-taking section of r5900_ops.h. `pending` is the translated block's
      cycles up to and including the instruction, which ctx->cycles does not hold yet. The
      interpreter adds each instruction's cycles before executing it and passes 0, so both
      modes see the same clock. Modelled: Status/Cause/EPC (as before), **Count** (ps2tek:
      increments every EE cycle; stored as `cop0_count_bias`, value = bias + u32(cycles); the
      kernel HLE's GetCop0(9) reads it through the same helper), **Compare** (storage; writing it
      clears Cause bit 15, the timer pending bit; Count == Compare raising the interrupt waits
      for M2 timers), BadVAddr (read-only, no exceptions are modelled), and plain storage for
      Index/Random/EntryLo0/1/Context/PageMask/Wired/EntryHi/Config/BadPAddr/Debug/TagLo/TagHi/
      ErrorEPC (`Ctx::cop0_regs`; there is no TLB or cache model behind them). **PRId** stays
      unmodelled (reads 0, logged once), because none of the allowed sources states its value.
      The reserved numbers 7, 17-22, 26, 27 and 31 are also unmodelled. The emitter hands exactly
      these (`ops::cop0_modelled` false) to the interpreter, which keeps the log in one place,
      and translates every other MFC0/MTC0. EI/DI/SYNC/CACHE are unchanged (EIE flip; no-ops).
    - **Performance counters (register 25).** Encoding, from the upstream performance.elf:
      bit 0 = 1 is MFPC/MTPC, bit 0 = 0 is MFPS/MTPS, bits 5..1 are the index. From
      performance.expected: both counters hold 32 bits (L2 89abcdef, L3 01234567). PCCR writable
      mask 0x800FFBFE (L4: 0x7FFFFFFF reads back 000ffbfe; bit 31 CTE is the driver's enable).
      An even index is PCR0 and an odd index PCR1 (L5, L6). MFPS of any index reads PCCR; MTPS
      of an index other than 0 is ignored (L7, L8). With CTE and event 1 ("processor cycle"), a
      counter advances only when its EXL/K/S/U bit matches the current mode. The mode is EXL if
      Status.EXL or ERL is set, otherwise KSU (0 K, 1 S, 2 U, 3 none). With event 0 or no mode
      bits it stays unchanged (L9-L12). Only event 1 is modelled; other events never count, and
      no recording exercises them. Counting is lazy and deterministic. Every register-25 access
      and every MTC0 Status first adds the Ctx::cycles elapsed since `cop0_perf_sync` under the
      current PCCR and Status. The approximation: a Status change made elsewhere (ERET, the
      kernel HLE) is seen at the next such access. Counters wrap at 32 bits; the overflow
      flag/exception is not modelled.
    - **VU memory (M1.15)** is served by the MMIO table (row "VU_MEM"), which keeps the RAM fast
      path unchanged. Per the ps2tek map: 0x11000000 VU0 code 4 KB (`Ctx::vu0_micro`, new),
      0x11004000 VU0 data 4 KB (the existing `Ctx::vu0_mem`, so EE stores are what
      VILWR/VLQI read), 0x11008000 VU1 code 16 KB and 0x1100C000 VU1 data 16 KB (`vu1_micro`,
      `vu1_mem`, plain storage for M5). ps2tek lists each VU0 memory as 4 KB in a 16 KB window;
      the model repeats it every 4 KB through that window (an assumption no recording tests).
      Accesses are byte-wise, so an unaligned access wraps inside the memory.
    - **ABI 5**: `cop0_count` renamed `cop0_count_bias`; `cop0_regs[32]`, `cop0_pccr/pcr0/pcr1`,
      `cop0_perf_sync`, `vu0_micro`, `vu1_micro` and `vu1_mem` appended after `handover`. Offsets
      before `handover` are unchanged. sizeof(Ctx) grows by about 37 KB; Ctx is always
      heap-allocated.
    - **Result:** interp autotests 23/24 (ee/lsu, ee_cop0/performance and vu0_macro/integer now
      pass) and `INTERP_FLOOR` goes from 20 to 23. The only failure left is vu0_macro/transfer
      (VCALLMS, M5, #13).

17. **Differential fuzzer: translated code vs the interpreter, compiled in-process from a shared
    object; parity means every architectural Ctx field incl. `cycles` (M1.8).** tools/fuzz/,
    target `recomp_fuzz` (Linux host tool; not cross-built, never linked into a game).
    - **Cases** are drawn from the decode table: one template word per Op is found by
      enumerating the decoder over the opcode fields, operand fields are randomized per Form and
      the word re-decoded, so only encodings that decode to the intended Op are emitted. A case is
      a list of items (plain op, load/store with its base setup, conditional branch/J/JAL + slot,
      JR/JALR through lui/ori, bounded loop, exit-port store) whose branch targets name later
      items, so every case terminates, is liftable (no branch in a slot) and stays valid when the
      minimizer drops items. SYSCALL and ERET are excluded (process-wide kernel HLE state;
      control transfer to EPC); every other op of the table is generated, including the
      hand-over and stop forms (TLB ops, unmodelled COP0, CTC2 CMSAR1/FBRST, VCALLMS(R), BC0x).
      Half of the cases are lifted with extra inventory block starts (what the profile loop feeds
      stage 3), so mid-function dispatch entries and JR targets inside blocks are exercised.
      State: every Ctx field, an 8 KB RAM window, the scratchpad and VU memory, biased toward
      edge values. Case (seed, batch, index) is reproducible on its own; code and state come
      from independent streams.
    - **Harness.** A batch is laid out, lifted and emitted by the real stages 3/4, compiled with
      cmake/game.cmake's flags (checked against that file at every run, so they cannot drift)
      plus `-fPIC -fno-gnu-unique`, in unity bundles of 100 emitted TUs, 3 compiler processes,
      linked `-shared -Wl,-Bsymbolic` and dlopened; the fuzzer exports the runtime and
      interpreter it links (ENABLE_EXPORTS). Each case then runs through `rt::run` with the
      batch's dispatch table, translate on and translate off, from the same state; the full Ctx
      (all fields but the three pointers, statically asserted to cover `sizeof(Ctx)`), the RAM
      window and the scratchpad are compared, and the whole 32 MB RAM after every batch.
      Rejected: a separate executable per batch (relink + process start per case), per-case
      TUs (header cost dominates), comparing without `cycles` (the emitter's per-block cycle
      accounting is exactly what the shared helpers do not cover).
    - **Also a failure:** a compiler warning in generated code (game.cmake calls it an emitter
      bug) and a hang (20 s alarm per case).
    - **Headers are snapshotted with the binary.** Batches compile against a copy of
      runtime/include, platforms/ps2/include and src/common taken when recomp_fuzz is linked
      (POST_BUILD), and every loaded batch reports sizeof(Ctx) and kAbiVersion, which must equal
      the fuzzer's. Found the hard way: a concurrent edit appended to Ctx in the middle of a
      long run, and every batch compiled after it disagreed with the fuzzer's own Ctx layout
      (hundreds of false COP0/VU-memory "differences"; all 7 minimized ones replay clean on a
      consistent binary).
    - **Minimizer:** ddmin-style over the item tree, one compiled batch per round holding every
      candidate (chunk removals, loop-body removals, slot -> nop, branch -> its slot,
      loop -> body, 1 iteration), accepting a candidate only while the first differing field
      class is unchanged; then the state is zeroed field by field. Output: a text `.case` file
      (items + non-zero state + the lifted disassembly as comments).
    - **Gate:** ctest `fuzz_regress` replays tests/unit/fuzz_regress/*.case, `fuzz_smoke` runs
      1 x 500 cases of seed 20260922; both in `make check` under ASan/UBSan (the interpreter
      side runs sanitized on random inputs). The 10^6 acceptance run is recorded in docs/fuzz.md.
    - **Found:** no semantic divergence. One emitter defect: TGEIU/TLTIU with immediate 0 and
      TGEU/TLTU with rt = $zero rendered `x >= 0ull` / `x < 0ull` (-Wtype-limits in generated
      code); now folded to true/false in `trap_cond` (emit.cpp), pinned by two case files.
    - **Acceptance:** seed 1000, 500 x 2000 = 10^6 sequences, 0 differences, 13434 s
      (74.4 sequences/s, compile-bound), 95.2% of translated-run cycles in translated code
      (docs/fuzz.md).

18. **Coverage (M1.9): one fixed-point loop for `recomp build` and the autotests runner; emit
    rewrites only changed files; a branch-likely with an untranslated slot stays native when not
    taken; HLE work costs no cycles.** Result: all 24 autotest ELFs reach a fixed point in 2
    rounds at 99.0%-99.9% translated cycles (ee_fpu/branch 98.95%), translated 23/24
    (docs/autotests-status.md).
    - **Loop.** Stages 2-6 moved from `cmd_build` into `profile::run_loop` (src/profile/loop.h).
      `recomp build` behaves as before and build.json gains `round_coverage`. `recomp verify
      --autotests --mode translated` now runs the same loop (`--rounds N`, default 5, cap 5) from
      scratch instead of one static round, so its coverage is post-loop. A guest that exits
      non-zero there still yields its trace (`allow_guest_failure`), so vu0_macro/transfer keeps a
      coverage figure. The report gains a `rounds` column and JSON gains `rounds_run`/`fixed_point`/
      `round_coverage`.
    - **Round reuse.** emit rewrote every TU each round, so ninja recompiled all of them (ccache
      hits, but still every compiler invocation: ee/alu round 2 = 159 compiles). `write_file`
      now leaves a file whose text is unchanged untouched (mtime kept), so round 2 compiles only
      the functions whose block set changed plus the dispatch table (ee/muldiv: 28 of ~155).
      Function text depends only on its own blocks, so it was already stable across rounds.
    - **Divide-by-zero guard.** gcc emits `beql $div, $zero, +8; break 7` for every division. The
      lifter keeps marking the pair Unimplemented (IR unchanged). For a branch-likely the emitter
      now evaluates the condition natively: not taken (the slot is annulled) continues natively at
      branch + 8; taken hands the pair over at the branch pc as before, and the interpreter
      re-evaluates the condition (register reads only) and writes any link. BC0xL keeps the plain
      hand-over. The same applies to a likely slot the emitter would hand over (`hands_over`) and
      to an invalid slot word. This removed 1% of interpreted cycles on ee/muldiv
      (98.84% -> 99.84%) and 0.1-1.0 points on the other ELFs. hello_main.cpp.golden is unchanged
      (hello has no such pair).
    - **What counts as a cycle.** HLE work (kernel syscalls, SIF/IOP servers) adds no cycles, so
      it is in neither the numerator nor the denominator. The SYSCALL instruction itself (1 cycle)
      runs in the interpreter and counts as interpreted, and so does the interrupt-return
      trampoline in the EE kernel area (0x7E000, not in the image). Relabelling these as
      translated was rejected: they really do execute in the interpreter. Together they are the
      whole remaining gap on every ELF (0.14%-1.05%). Making the emitter call the kernel HLE
      directly is a possible later step towards the M6 >= 99% target, not needed for M1.
    - **Diagnostic.** `Trace::interp_cycles`: per-unit-pc cycles the interpreter ran while
      translation was on, written as the optional trace.json key "interp_cycles" only when
      non-empty. Its sum is exactly cycles_total - cycles_translated. Recorded in dispatch.cpp
      (its own copy of the run-until-known loop, used only when tracing a translated run); stage
      2 ignores the key; interp.cpp is unchanged.

## 2026-09-23 — M2

19. **ps2sdk samples are built as shipped from the image and ledgered through a manifest; two own
    ps2sdk programs with derived (not hardware) expecteds fill the kernel paths no sample reaches
    (M2.1).** `tests/elf/samples.mk` builds 8 of the image's 41 buildable EE samples
    (kernel/timer_alarm, timer_alarm_stop, timer_alarm_sleep, systemTime; libcglue/nanosleep,
    regress, rewinddir; graph) with their own Makefiles and **no variable overrides** (the
    samples keep their defaults, e.g. SCREEN_DEBUG=1 in nanosleep/rewinddir, so they need the GS
    kernel calls first). Sources are the image's `$PS2SDK/samples`, verified byte-identical to
    ps2sdk 3304cd8 for every used directory. The build runs in a fixed scratch path, because
    `-gdwarf-2` records it. Two clean builds gave the same `tests/elf/bin/samples/SHA256SUMS`,
    and the TARGETS.md #2 row carries that manifest's sha256. The sample corpus has no explicit
    thread scheduling, INTC VBLANK handler, kernel `iSetAlarm`/`ReleaseAlarm` or DMAC completion
    handler (its alarms are libkernel's TIMER2 `SetTimerAlarm`, its vsync waits poll GS CSR).
    `tests/elf/ee/kthread.c` and `kintr.c` (our code, built with the samples' own
    Makefile.eeglobal) cover those paths. Their `.expected` files are hand-written from EE kernel
    rules, every token justified in docs/samples-baseline.md, and marked "derived, not hardware"
    in the ledger. They log to memory and print only at the end, so IOP latency inside printf
    cannot reorder anything. `tools/legal-scan.sh` changes, as #11 did: check 5 accepts an ELF
    under `tests/elf/bin/samples/` when that manifest names it, and check 2 excludes those ELFs
    because libcglue carries `rom:ROMVER` (the same string, no BIOS data). The manifest also
    lists `host/testfiles/dummy`, the output of regress's own `input` rule, for the M2 host:
    work. Baseline (docs/samples-baseline.md): kthread already matches its expected through the
    current HLE. Everything else stops at the missing TIMER2/INTC interrupts, idle clock
    advance, VBLANK/CSR, kernel alarms, GsPutIMR/SetGsCrt, GIF DMA or fileio on host:.

20. **Virtual clock, TIMER0-3/INTC/VBLANK, interrupts at safe points, idle clock advance, kernel
    alarms, `--frames N` (M2.2). Runtime ABI 6.**
    - **Clock** (ps2/clock.h). Everything time-based is a pure function of `Ctx::cycles` (EE
      cycles, 294.912 MHz); BUSCLK = cycles / 2. NTSC field = exactly 59.94 Hz = 24600576/5 EE
      cycles; the k-th VBLANK start is at ceil(k * 24600576 / 5), k >= 1. H line = 1/262.5 field
      = 49201152/2625 cycles (9371.6 BUSCLK; ps2tek says ~9370); VBLANK end = 22 lines later
      (ps2tek VBON). Integer arithmetic only (128-bit intermediates). Nothing reads the host
      clock; no RTC was touched.
    - **TIMER0-3 + INTC** (ps2/timer.h, MMIO rows TIMER 0x10000000-0x10001FFF, INTC
      0x1000F000-1F). Counters are evaluated lazily: each timer keeps its count at the tick index
      of its last sync; every register access and every event service first syncs all timers and
      the VBLANK lines to the access cycle, in closed form (no per-tick loop, so a jump over 2^40
      cycles costs the same as one tick). Flags EQUF/OVFF are write-1-to-clear and edge-
      triggered (ps2tek): the INTC line (9 + n) is raised only when a flag goes 0 -> 1.
      Assumptions no allowed source settles, pinned by tests/unit/timer_test.cpp: a flag is only
      set when its enable bit is set; ZRET makes the period COMP + 1 (the counter shows COMP, then
      0); FFFF -> 0 is an overflow also under ZRET; the gate (MODE bit 2) is not modelled (logged
      once). I_STAT write-1-to-clear, I_MASK write-1-to-reverse; `_EnableIntc`/`_DisableIntc`
      now edit that I_MASK (single source of truth). VBLANK start/end raise lines 2/3.
    - **GS privileged registers** (ps2/gs.h, 0x12000000-0x12001FFF): CSR HSINT/VSINT are
      functions of the clock (set once a line / VBLANK start happened since last cleared), FIELD
      = parity of the VBLANK count, SIGNAL/FINISH/EDWINT settable by the GIF later (M2.3); the
      rest is 64-bit storage. GsPutIMR/GsGetIMR store IMR there; SetGsCrt is recorded. (Overlap
      with M2.3: these three kernel calls were needed for nanosleep's `init_scr`; ResetEE, GIF
      DMA and the GS interrupt stay M2.3.)
    - **One pending word:** `Ctx::next_event` (u64, inserted after `handover`) = the cycle of the
      next scheduled event (VBLANK start/end, timer flag edge, kernel alarm, --frames stop), or 0
      to force a look (EI via `ops::cop0_ei`, MTC0 Status, ERET, I_MASK/timer register writes,
      SetAlarm, the handler return). Safe points test `cycles >= next_event` and call
      `ps2::events_service` (ps2/events.h): the interpreter between units (never inside a
      branch + slot), translated code at every back-edge (`RECOMP_POLL(ctx, head)` before a goto
      to a block at or before the current one returns to the dispatcher at the loop head), and
      `rt::run` on every return to the dispatcher (calls, returns, indirect jumps, function
      ends, hand-overs after their unit). Forward gotos do not poll: a function without a
      back-edge ends in bounded time. The service syncs the devices, applies the --frames stop,
      lets the kernel deliver, and recomputes next_event; a due source that cannot be delivered
      (interrupts off, inside a handler) is not rescheduled, it waits for the next force.
      `Ctx::pending_irq` stays reserved (always 0) so the fuzzer's field list and the layout up
      to `handover` are unchanged.
    - **Delivery** goes through the existing kernel path (DECISIONS #12): when a thread runs
      with Status IE and EIE set and EXL/ERL clear and no handler is active, the kernel saves
      the thread, runs the chain on the kernel stack and returns through the 0x7E00 trampoline.
      Order (Play! PS2OS.cpp dispatcher, reference only): DMAC channels first, then INTC lines
      ascending with the kernel alarms at line 12 (TIMER3); I_STAT/D_STAT is acknowledged before
      the handlers; a pending unmasked line without handlers is dropped; an INTC/DMAC chain
      stops at a handler returning < 0. Handlers get a0 = cause, a1 = arg, a2 = 0. The handler
      return sets next_event = 0 and reschedules (strict priority, as before).
    - **Interrupt position differs between modes** (allowed): per unit in the interpreter, per
      back-edge/dispatcher return in translated code, and MMIO reads inside a translated block
      see `cycles` as of the block start. Both are deterministic functions of the virtual clock;
      the output of every sample checked here is the same in both modes except where the sample
      prints elapsed clock ticks (systemTime).
    - **Idle.** When no thread can run, the kernel takes pending sources, else advances `cycles`
      to `events_next_wake()`: the earliest of the --frames stop, the next kernel alarm, and the
      next VBLANK/timer edge on an INTC line that is unmasked and has a handler. Only when none
      exists is it a deadlock (249). Skipped cycles go to `Trace::cycles_idle` and are left out
      of `cycles_total` (no instruction ran; DECISIONS #18). Consequence: every ps2sdk program
      has libkernel's TIMER2 overflow handler enabled, so a program that parks all its threads
      (SleepThread in nanosleep/rewinddir, kintr blocked on the missing ch9 DMA) now idles
      forever, as the hardware does, instead of stopping with 249; `--frames N` ends it.
    - **Kernel alarms** (SetAlarm 0xFC / _SetAlarm 0x18, iSetAlarm -0xFD / -0x1E, ReleaseAlarm
      0xFE / 0x19, iReleaseAlarm -0xFF / -0x1F), semantics of ps2sdk's alarm patch
      (ee/kernel/src/srcfile/src/alarm.c): `time` H-sync ticks from now, ids 0..63 lowest free,
      -1 when 64 are set, equal targets fire in set order, one group per interrupt, callback
      (id, target & 0xFFFF, common) with the caller's $gp in interrupt context; ReleaseAlarm
      returns the ticks elapsed since SetAlarm, -1 for an unknown/fired id. TIMER3 registers are
      not used for this (a guest that programs T3 itself gets a plain timer).
    - **`--frames N`** (main_stub): stops with exit 0 and flushed stdout at the first safe point
      at or after the N-th VBLANK start (cycle ceil(N * 24600576 / 5)); from idle exactly there.
      The profile run (src/profile) no longer passes `--frames 1` (it was ignored until now and
      would cut every profile run at 16.7 ms): `ProfileOptions::frames` defaults to 0 = no limit.
      A never-ending sample therefore still hits the profile run's 120 s cap and keeps its
      round-1 static translation (no coverage figure); a frame budget for such programs is
      M2.5/M2.6.
    - **ABI 6:** `Ctx::next_event`, `RECOMP_POLL`, `ops::cop0_ei`, `Trace::cycles_idle`.
      hello_main.cpp.golden gains exactly 22 `RECOMP_POLL` lines, one before each backward goto.
    - **Not done here:** DMAC channel 9 (toSPR) completion for kintr phase 3 (M2.3), GIF
      DMA/FINISH (M2.3), the GS interrupt line, COP0 Count == Compare, timer gates, PAL.
21. **Legal-scan check 2 also excludes `docs/*.md`** (in effect since e264f11; this entry was lost
    to a concurrent rewrite of this file and is restored here). Documentation prose names the
    `rom:ROMVER` probe string when explaining why the IOP HLE answers "not found"; like the
    tracking files, docs are prose and carry no binary data.


22. **host: fileio: the FILEIO RPC server (0x80000001) is backed by one host directory, with a
    path boundary that is the same on Linux and Windows, deterministic stat/dread, and the ioman
    layer split out of the RPC marshalling (M2.4).**
    - **Which RPC.** Every ps2sdk sample here uses libcglue's default fio ops (`__fioOpsInitialize`
      -> `fioOpen`/`fioDread`/...), i.e. only server 0x80000001, functions 0-4 and 6-12.
      No fileXio/iomanX server id is bound by regress or rewinddir; the only unknown-RPC
      line in their runs is the pre-existing `iopheap load ... rom:ROMVER`. Unknown fileio
      functions (ioctl 5, format 14, adddrv/deldrv 15/16) still answer -EIO and are logged once;
      chstat (13) is accepted when the path exists and changes nothing (modes and times are fixed).
    - **Layers.** `ps2/iop/fileio.h` (platforms/ps2/src/iop/fileio.cpp) is the ioman layer: one fd
      space (0..2 console, ttys and host files/dirs from 3, lowest free first, 128 handles, then
      -EMFILE), the path mapping and every errno. `rpc_servers.cpp` only unpacks the
      fileio-common.h argument structs and writes back what the IOP server DMAs: the int result,
      io_stat_t (40 bytes) for getstat, io_dirent_t (300 bytes) for dread, and for read the payload
      straight to `ptr` plus a `_fio_read_data` with size1 = size2 = 0 (the real server splits the
      unaligned head/tail into that block for the EE end function; the bytes the EE ends up with
      are the same).
    - **Host root.** Runtime option `--host-dir <dir>` (runtime/src/main_stub.cpp); default =
      `<executable dir>/data` when that directory exists (the dist/<triple>/<title>/ layout that
      src/package creates), else the executable's directory. Never the working directory. The root
      is canonicalised once (so it may itself be reached through a link). `src/package` is
      unchanged: the pipeline knows no host: data for a game (regress's test input is a test
      fixture, copied by the tests, not by packaging). libcglue's cwd is `host:/` because argc is 0,
      so `host:/x` = `<root>/x`.
    - **Path boundary (security; tests/unit/fileio_test.cpp).** `host:`/`host0:` only (anything
      else -ENODEV). The rest is split on `/` and `\`; empty and `.` components dropped; `..` pops
      a component and is -EACCES when it would leave the root. Nothing is resolved against the
      host (`host:/etc/passwd` is `<root>/etc/passwd`, `host:C:\x` is rejected). Every component
      must be a portable name (no control chars, none of `<>:"|?*`, no trailing `.`/space, not a
      Windows device name CON/PRN/AUX/NUL/COM0-9/LPT0-9 with or without extension, valid UTF-8),
      else -EACCES: the guest sees one answer on both hosts, and drive letters/ADS/device files
      cannot be named. No component below the root may be a symlink (Linux `symlink_status`) or,
      on Windows, any reparse point (`GetFileAttributesW`, since libstdc++ does not report links
      there), pointing inside or not, dangling or not: -EACCES. This is stricter than needed for
      in-root links but needs no canonicalisation race reasoning and behaves identically on both
      hosts. Remaining gap (documented, not fixed): a check-then-use race if something else
      swaps a directory for a link while the game runs; hard links are followed (they are files
      the user placed in the root).
    - **Determinism.** dread snapshots the directory at dopen, keeps only openable entries
      (portable names, no links, regular files and directories), sorted by UTF-8 bytes; no `.`/`..`
      (Play!'s host device does not return them either, and Play! is the stdout oracle); dread
      returns strlen(name), 0 at the end (Play! Iop_Ioman.cpp). getstat/dread report fixed modes
      (files 0x16 = FIO_SO_IFREG|R|W, directories 0x27 = FIO_SO_IFDIR|R|W|X; libcglue prints them
      as 100666 / 40777), size from the host, and a fixed timestamp 2000-01-01 00:00:00 for
      ctime/atime/mtime: regress prints mtime but never checks it, so determinism wins over the
      file's real mtime. No wall clock. Files use std::fstream with our own position per fd, flushed
      after every write; O_RDONLY/WRONLY/RDWR/CREAT/TRUNC/APPEND/EXCL follow ioman flags. remove of
      a file this guest has open is -EBUSY on both hosts (Linux would unlink, Windows refuses).
    - **Errno** (negated, newlib numbering): ENOENT 2 (missing / parent missing), EIO 5, EBADF 9
      (bad fd, wrong access mode), EACCES 13 (boundary, host refusal, rmdir of the root), EBUSY 16,
      EEXIST 17 (mkdir existing, O_CREAT|O_EXCL), ENODEV 19 (not host:, or no root), ENOTDIR 20,
      EISDIR 21 (open/remove a directory), EINVAL 22 (bad whence / negative offset), EMFILE 24,
      ENOTEMPTY 90.
    - **Gate.** `e2e_samples_regress` (tests/e2e/regress.cmake, --no-translate) in make check:
      14/14 self-checks, the summary line, what the tests leave in the copied host dir. Its
      `recomp build` exits 1 after linking because the never-ending sample's profile run hits the
      120 s cap (#20); the script accepts exactly that failure when the binary exists, so the test
      costs ~2.5 min until M2.5/M2.6 give profile runs a frame budget. fileio_test also runs
      regress.elf and rewinddir.elf in-process in the interpreter (fast).
    - **Verified:** regress 14/14 in interp, translated (`--rounds 2`) and a cross-built Windows
      .exe run natively on this host; all three stdouts are byte-identical (sha256 b418dd2a...77eb).
      The Windows-only reparse-point branch has no unit test (the unit tests run in the Linux
      container).
23. **DMAC channels 0-4/8/9 with deterministic completion events, GIF PATH3 parsing into a GS
    register file, GS privileged events, VIF1 storage, CPCOND0, ResetEE (M2.3).** Runtime ABI
    unchanged (6): Ctx is untouched.
    - **DMAC** (ps2/dmac.h). Registers of channels 0-4 (VIF0, VIF1, GIF, IPU_FROM, IPU_TO) and
      8/9 (SPR_FROM, SPR_TO): CHCR/MADR/QWC/TADR/ASR0/ASR1/SADR (ps2tek bit layouts). Normal
      mode and source chain (REFE/CNT/NEXT/REF/REFS/CALL/RET/END; CALL pushes MADR + QWC*16 into
      ASR[ASP], a third nested CALL ends the transfer, logged; RET pops or, at ASP 0, ends after
      its data; TIE with a tag's IRQ bit ends after that tag's data; a chain start with QWC > 0
      first moves MADR's qwords and takes CHCR.TAG as the last tag, ps2tek). TTE hands the tag
      qword to the device first: the GIF skips it (Play! GIF::ReceiveDMA, reference only),
      SPR_TO stores it. Sinks: GIF -> PATH3 parser, SPR_TO -> scratchpad at SADR (wraps at
      16 KB), SPR_FROM normal mode copies scratchpad -> MADR; VIF0/VIF1/IPU_TO payloads are walked
      and discarded (VIF is M5; logged once). Not modelled, logged once, STR stays set:
      destination chain, interleave, VIF1 DIR = 0, IPU_FROM. D_CTRL.DMAE, the D_PCR priority
      bits and D_ENABLEW's suspend are not consulted (the BIOS sets DMAE at boot; there is no
      BIOS); channels do not share bus time.
    - **Addressing.** MADR/TADR/ASR/tag ADDR bit 31 = scratchpad (offset & 0x3FF0); otherwise
      bits 0-30 are physical and below 0x10000000 main RAM modulo 32 MB, masked per qword so a
      transfer wraps; any other address reads zeros / drops writes (logged once).
    - **Timing.** The data moves when STR is written (the whole walk at once, memory as of that
      instant). The observable completion - CHCR.STR clear, D_STAT CIS bit n, the DMAC
      interrupt, CPCOND0, and the GS SIGNAL/FINISH events the GIF parsed - happens at
      `done = start + 16 + 2 * Q` EE cycles, Q = data qwords + DMAtags read (a TTE tag counts
      once): one qword per BUSCLK plus an 8-BUSCLK setup. The completion is an event of the M2.2
      queue: `dmac::next_event()` lowers Ctx::next_event when STR is written and enters
      events_service's minimum and events_next_wake (so an idle guest wakes for it);
      `dmac::sync(now)` performs every completion due by `now` in (cycle, channel) order and
      runs at every events_service / idle advance and before every read of a channel register,
      D_STAT, CPCOND0 or GS CSR, so a polling guest sees it at exactly `done` (translated code:
      at its block-start cycle, as DECISIONS #20 states). A CHCR write clearing STR abandons the
      transfer (nothing completes).
    - **D_STAT without touching the SIF module.** ps2/sif.h keeps D_STAT for SIF0-2 and every
      mask bit (CIM), and D_CTRL/D_PCR/D_SQWC/D_RBOR/D_RBSR/D_STADR as storage. ps2/dmac.h now
      fronts 0x1000E000-0x1000E0FF: accesses are forwarded to sif::mmio_read/mmio_write, and a
      D_STAT read ORs in the CIS bits of channels 0-4/8/9, which dmac.cpp owns; a D_STAT write
      clears them as well. The kernel's DMAC path uses dmac::pending/ack/set_mask (one merged
      view, one mask). Reason: src/iop/** and sif.h belong to the concurrent M2.4 work; moving
      D_STAT out of sif.cpp is a later clean-up.
    - **CPCOND0** = ((~D_PCR.CPC | D_STAT.CIS) & 0x3FF) == 0x3FF (ps2tek). BC0F/BC0T/BC0FL/BC0TL
      now execute in the interpreter (libdma's dma_wait_fast spins on BC0F) instead of stopping
      with 253; the emitter keeps handing BC0x over to the interpreter (emit.cpp unchanged), so
      both modes share one implementation.
    - **GIF** (ps2/gif.h). PATH3 qwords from DMAC ch2 and the GIF FIFO window (0x10006000) go
      through one parser that keeps its position across qwords and transfers: GIFtag NLOOP/EOP/
      PRE/PRIM/FLG/NREG (0 = 16)/REGS; PACKED with every descriptor format (RGBAQ takes the Q of
      the last PACKED ST, XYZ(F)2 with ADC -> XYZ(F)3, FOG from bits 100-107, A+D, NOP, 0xB
      dropped), PRE writes PRIM (PACKED only), REGLIST (64 bits per descriptor, odd NREG*NLOOP
      padding, A+D/NOP output nothing), IMAGE (two HWREG writes per qword), NLOOP 0 = EOP only.
      GIF_CTRL.RST resets the parser; GIF_TAG0-3 show the last tag; GIF_STAT reads 0 (idle).
      PATH1/PATH2 are M5.
    - **GS register file = the M3 interface.** Every GIF write goes through gs::gp_write(addr,
      value), which stores all 64 bits per general register (addresses named in ps2sdk
      gs_gp.h; others dropped and logged once each; NOP 0x7F silent) and returns the CSR events
      it raises. No rasterisation: M3's software GS attaches there (vertex kicks on XYZ2/XYZF2,
      host->local transfers on HWREG, the rest read back with gp_read). SIGNAL: SIGID =
      (SIGID & ~IDMSK) | (ID & IDMSK) + CSR.SIGNAL (a SIGNAL while CSR.SIGNAL is set would stall
      the GS; applied at once, logged once); FINISH: CSR.FINISH (drawing is instant); LABEL:
      LBLID under its mask, no event. DMA-borne events are applied at the transfer's completion
      cycle (so FINISH is never visible before the DMA that carried it completes), FIFO-borne
      ones at once.
    - **GS privileged registers.** M2.2's CSR clock bits are unchanged; added IMR as the
      interrupt mask, SIGLBLID (0x12001080), and the GS interrupt: raise_events raises INTC
      line 0 when it newly sets SIGNAL/FINISH/EDWINT with the matching IMR bit (8/9/12) clear.
      HSINT/VSINT do not raise line 0 (INTC 2/3 carry VBLANK). A CSR read or write syncs the
      DMAC first.
    - **VIF1** (ps2/vif.h): 0x10003C00-0x10003FFF storage, FBRST.RST zeroes it.
    - **ResetEE** (syscall 1): INIT_DMAC stops channels 0-4/8/9 without completing them and
      zeroes their registers and CIS bits (the SIF channels keep running: the HLE IOP link must
      survive), INIT_VIF1 and INIT_GIF reset those models; VU0/VU1/VIF0/IPU bits are logged once.
    - **Tests.** tests/unit/dmac_test.cpp (normal + chain walking incl. CALL/RET/END/TTE/TIE,
      addressing, completion timing, CIS/CIM, CPCOND0 with a bc0f spin, delivery through the
      kernel, ResetEE, kintr.elf to its printed end == kintr.expected), tests/unit/gif_test.cpp
      (PACKED/REGLIST/IMAGE, EOP, A+D into the register file, SIGNAL/LABEL/FINISH -> CSR, IMR vs
      INTC 0, FINISH at the DMA completion cycle, TTE skip, FIFO, VIF1, graph.elf's last sprite
      in XYZ2). Changed expectations (behaviour now modelled, nothing deleted): interp_test's
      two BC0x rows (execute instead of 253), mmio_test's "unhandled" example addresses (GIF/
      DMAC/VIF1 are devices now; IPU/VIF0 still are not), timer_test's kintr log (now ends in
      `d`).
24. **Legal-scan check 2 also excludes `tests/unit/fileio_test.cpp`.** It asserts that opening
    `rom0:ROMVER` is refused with -ENODEV (only host:/host0: map to a directory; there is no ROM
    by design). Same reasoning as #14.
25. **Answers to Q1-Q3 (2026-09-23).** (Q1) recomp's own code is
    **all rights reserved** for now (LICENSE); the repo stays private (both superseded by #70: MIT, public). Consequently PS2Recomp
    (GPL-3) stays reference-only and is never forked or copied (DECISIONS #5's "fork viable
    pending license answer" resolves to: own translator, which is what shipped). Third-party
    components keep their own licenses (LICENSES.md). (Q2) `~/.wslconfig` stays at 6 CPUs /
    16 GB; build parallelism rules of #9 stand. (Q3) commits keep the identity that the GPG key
    BF4EC01CF005B9D8 carries, so GitHub shows them as verified.

26. **`--deterministic` state hash, `verify --determinism`, profile frame budget, samples runner
    and floor (M2.5, M2.6).** docs/samples-status.md has the audit, the per-sample results and
    the line-by-line justification of every frozen `.expected`.
    - **Audit.** No host clock, random source, getenv, locale or libm transcendental reaches
      guest-visible behaviour; dread is already sorted, stat/dirent bytes are all written, the
      `unordered_set`s only de-duplicate stderr logs, no RTC is modelled (nothing to pin). No
      guest-visible fix was needed. Known host dependence, not changed: the default host: root
      is the executable's directory, whose listing names the binary (`x` vs `x.exe`); every
      determinism run therefore passes an explicit `--host-dir`.
    - **Hash.** The hashed state is defined once, platforms/ps2/include/ps2/state_hash.h
      (platform-specific, so in platforms/ps2 per CONTRIBUTING.md rule 6): the architectural Ctx
      fields (not ram/spr/trace pointers, pending_irq, handover, next_event), EE RAM,
      scratchpad, the GS privileged and general registers + PACKED Q, VU0/VU1 memories, all
      little-endian with 4-byte tags. runtime/include/recomp/state_hash.h hashes it with XXH64
      (own implementation, checked against the published vectors) at every VBLANK start via a
      new frame hook in ps2/events.h (called at the first safe point / idle advance at or after
      it, before `--frames` and before delivery; an idle jump over k fields gives k records
      with the observed state) together with the stdout byte count and XXH64 of stdout so far
      (a tee on the SIO sink), and with SHA-256 at exit. The game links src/common/sha256.cpp
      through runtime/CMakeLists.txt when it is not the host build. `--hash-out <path>` writes
      hash.json (implies `--deterministic`); `--deterministic` alone prints the final SHA-256s.
      Nothing changes when neither flag is given.
    - **Scope.** Required: byte-identical hash.json across runs of one binary in one mode with
      the same host-dir contents, and across hosts (no host-dependent bytes in the file).
      Not required: equality across modes, because interrupts land at different instructions
      (#20); only the final stdout_sha256 of timing-independent programs is compared across
      modes (all samples but systemTime agree).
    - **`recomp verify --determinism <binary> --runs N [--frames N] [--no-translate]
      [--host-dir d] [--jobs N]`** (verify::verify_determinism_hash): N runs, each with a fresh
      copy of the host dir, hash.json compared byte for byte, first differing frame reported;
      runs may execute in parallel (std::thread, Linux host tool only). The M0
      stdout+trace `verify_determinism` and its tests are unchanged.
    - **Profile frame budget.** `LoopOptions::profile_frames` / `recomp build --profile-frames
      N`, default 600 (10.01 s of guest time; 0 = none), passed as `--frames` to every profile
      run, plus `profile_args` for runtime options (the samples runner's host dir). A
      never-ending program's profile run now ends with a trace, so it gets a coverage figure and
      `recomp build` exits 0; tests/e2e/regress.cmake no longer accepts the 120 s-cap failure
      (and takes ~6 s instead of ~2.5 min). `--expect` compares the budgeted run's output.
    - **Samples runner** (`recomp verify --samples <dir> --mode interp|translated|both`,
      src/verify/samples.{h,cpp}; the autotests builder became `autotests::build_elf`, shared).
      Per-sample `<name>.run` specs hold runtime options only (`frames`, `host`; anything else
      is rejected). A sample passes when it builds, all 3 runs exit 0 with identical hash.json,
      and run 1's stdout equals `<name>.expected` where one exists. Frame budgets were chosen
      so no output-relevant event is near the stop: timer_alarm 300 and timer_alarm_stop 420
      instead of M2.2's proposed 600 (600 cost 54 s per interp run and left 10 ms between
      timer_alarm_stop's second 5 s alarm and the stop).
    - **Expecteds.** Frozen after re-deriving from the ps2sdk 3304cd8 sources (written by hand,
      then compared: identical): timer_alarm, timer_alarm_stop, timer_alarm_sleep, regress,
      rewinddir (regress/rewinddir lines that come from our host: device's documented rules -
      fixed modes/timestamp, sorted dread without `.`/`..` - are marked so). Not frozen:
      nanosleep (`We have waited: 55002 milliseconds` includes 2 ms of our cycle model's
      scr_printf cost, not derivable from the source), systemTime (prints per-mode cycle costs;
      a property check is not what the byte-exact runner does), graph (prints nothing).
      Determinism is checked for all of them.
    - **Gate.** ctest `samples_gate` (tests/e2e/samples_gate.cmake): interp mode, 3 runs, floor
      `tests/elf/bin/samples/FLOOR` = 10 (all). ~2 min in make check. Translated mode (85 min,
      fixed point in 2 rounds everywhere except graph, 4) is run by hand: 10/10, coverage
      98.95%-100%.

27. **gsKit examples: fetched at the image's gsKit commit, built with gsKit's own CMake command
    lines, debug sections stripped, assets copied only when evidently gsKit/ps2dev's own work;
    ledgered through a manifest (M3.1).** The ps2dev image installs gsKit 8ef73d0 (its
    `gsKit.pc` records the commit) without the examples and without CMake. `tests/elf/gskit.mk`
    fetches GitHub's archive of 8ef73d0 (sha256-pinned; `GSKIT_TARBALL=` for an offline copy),
    never into the repo, and replays verbatim the compile/link lines gsKit's CMakeLists produces
    with the image's toolchain file, captured once from `cmake --build -v` in a throwaway
    container (CMake/pkgconf installed there only). Differences, all command-line/post-link, no
    source edits: the image's installed gsKit libraries instead of an in-tree rebuild, and
    `objcopy --strip-debug` (57 MB -> 12 MB; DWARF only, recomp never reads it). Result:
    byte-identical to gsKit's own CMake build at the same path after the same strip (20/20), and
    two clean builds give the same `tests/elf/bin/gskit/SHA256SUMS` (sha256 e37c8209..., the
    TARGETS.md #3 gsKit row). 20 of 21 examples; linuz-texture is not built (its source embeds
    a third-party character drawing). Assets: gsKit records no provenance for its images, so
    only 7 files that are evidently gsKit/ps2dev's own work are copied to
    `tests/elf/bin/gskit/host/<example>/` (alpha.tiff, fontm test.bmp, pixelperfect
    128x128/132x132.png, png-texture test.png, texstream.png, ps2dev.jpg). Photos, stock images,
    art of unknown origin, the DejaVu/Arial/Lucida fonts and the IJG test image stay out; the
    examples that need them run without them (M3 needs own stand-ins or a gate decision,
    docs/gskit-baseline.md). `tools/legal-scan.sh`, as #19: check 2 excludes
    `tests/elf/bin/gskit/*.elf` (libcglue's `rom:ROMVER`; fontm/pixelperfect/modetest* also
    name `rom0:FONTM`/`SIO2MAN`/`PADMAN`, strings only), and check 5 accepts an ELF there when the
    manifest names it; both tested in both directions. Baseline (docs/gskit-baseline.md): all
    20 build and run to `--frames 120` with exit 0 and nothing drawn. Blockers: the UCAB alias
    0x30000000 folds into MMIO in `recomp/mem.h` (14 examples first; gsKit's render queues live
    there; a scratch experiment mapping it to RAM clears it and lets vsync run to its end),
    libcdvd `sceCdReadClock` RPC 0x80000593 (4), LOADFILE RPC 0x80000006 + padman (2),
    `rom0:FONTM` (2, BIOS data, never available).

28. **Play! oracle: libretro core + retroarch under xvfb/llvmpipe, one 1-line Play! patch,
    frame rule "recomp N = Play! N+1", pure-Python SSIM (M3.2).** docs/oracle.md has the details.
    - **Image `recomp-oracle`** (docker/oracle.Dockerfile, compose service `oracle`; `gmake
      oracle-image`, `gmake oracle-smoke`; not in `make check`). Play! pinned at
      83700b2c31e593bc94e845b4b31b797be84dda59, libretro core only, ninja -j3 (#9). Play!'s own
      HLE BIOS boots the bare ELF (the libretro core accepts `.elf` directly); no Sony BIOS.
    - **Patch, because it could not be avoided** (docker/oracle/play-force-vblank-flip.patch):
      `SetVBlank` -> `Flip(FLIP_FLAG_FORCE)`. Upstream presents only when GS registers changed,
      and the core's `retro_run` blocks until a present. Every program that stops drawing (or
      never draws) therefore hung retroarch forever, and frame counts would not have been
      VBLANKs. Only the host-side present changes, not the emulation.
    - **Frame alignment, measured on graph.elf** (one sprite per vsync): Play! frame F shows F-2
      sprites; recomp `--frames F` has sent F-1. So recomp `--frames N` is compared with Play!
      frame N+1. Play! spends its first field booting. Measured for ELF boot only; the disc
      boot must be measured again at M4.
    - **Play! is not a CPU oracle:** 11/24 ps2autotests match the hardware `.expected`
      (recomp: 23/24). A stdout disagreement is settled against hardware-derived data, never by
      changing recomp to match Play!. hello.elf (SIO 0x1000F180) and ee/alu match exactly.
    - **SSIM** = 8x8 uniform window, stride 1, valid windows, mean; K1 0.01, K2 0.03, L 255;
      BT.601 luma in exact integers (or the mean over R/G/B). tools/oracle/ssim.py uses the
      stdlib only (zlib PNG reader), so nothing new goes into LICENSES.md for it, and its unit
      test runs in `make check` (Makefile `check` recipe, after ctest). Adjacent graph frames
      (one sprite apart) still score 0.984, so the 0.97 gate cannot catch an off-by-one frame;
      the alignment has to be right by construction.

29. **GS local memory, transfers, display circuits and `--dump-dir` (M3.4).** Runtime ABI
    unchanged: Ctx is untouched (VRAM lives in the platform module like the GS registers).
    - **Sources.** ps2tek, the primary reference, gives the PSM codes, the units (base pointers
      in words/64 resp. words/2048, widths in pixels/64) and BITBLTBUF/TRXPOS/TRXREG/TRXDIR/
      HWREG, but (page as read 2026-09-23) has **no block/column arrangement tables and no
      PMODE/SMODE2/DISPFB/DISPLAY/BGCOLOR bit layouts**. The display bit layouts come from
      ps2sdk's `common/include/gs_privileged.h` GS_SET_* macros (AFL-2.0, reference). The
      arrangement is written as closed-form bit interleavings (ps2/gs/local_memory.h):
      CT32/T8 blocks `x0|y0<<1|x1<<2|y1<<3|x2<<4`, CT16/T4 `y0|x0<<1|y1<<2|x1<<3|y2<<4`, CT16S
      `y0|x0<<1|y2<<2|y1<<3|x1<<4`, Z formats = the colour table XOR 24; column word
      `x0|y0<<1|(x>>1)<<2`, 16-bit halves by x >> 3, 8/4-bit with the row-pair swap of even/odd
      columns and byte/nibble `2*(x>>3) + ((y>>1)&1)`. Verified exhaustively in a throwaway
      harness (not committed) against the arrangement Play! (BSD-2, 83700b2, read for
      behaviour, nothing copied) implements: CT32, Z32, CT16, CT16S, Z16, Z16S, T8, T4 over 256
      x 2 page rows at bw 4, 0 mismatches. Inferred, not checked against any source: PSMZ24 =
      Z32's arrangement, T8H/T4HL/T4HH = bits 24-31/24-27/28-31 of a CT32 cell (Play! agrees on
      the latter via its CT32 indexer); pages per row for T8/T4 = bw/2 (odd bw truncated, as
      Play!). tests/unit/gs_memory_test.cpp pins the tables row by row and ~100 coordinates.
    - **Transfers** (ps2/gs/transfer.h). TRXDIR latches BITBLTBUF/TRXPOS/TRXREG and starts;
      coordinates wrap mod 2048 (ps2tek); host->local is one little-endian bit stream of
      transfer bits per pixel (CT24/Z24 3 bytes, T4 low nibble first), rows unpadded, the rest
      of the last doubleword and HWREG data without a transfer dropped (logged once), each pixel
      written through its own field only; local->local at the TRXDIR write in the TRXPOS DIR
      order, read-then-write per pixel (overlap follows the order); local->host generates the
      same stream on read (`transfer::read64`). **Not wired:** the EE end of the readback (VIF1
      FIFO 0x10005000 / DMAC ch1 DIR = 0) lives in mmio.cpp/dmac.cpp, which belonged to the
      concurrent M3.3 work, and no target reads VRAM back (docs/gskit-baseline.md). BUSDIR is
      not consulted. GIF IMAGE needs no change: gif.cpp already writes HWREG; gs::gp_write now
      forwards TRXDIR/HWREG to the transfer and XYZ2/XYZF2/XYZ3/XYZF3 to `gs::draw_kick`
      (ps2/gs/draw.h), the M3.5 rasterizer entry point (a no-op now).
    - **Display** (ps2/gs/display.h). Display rectangle per circuit = Play!'s GetDisplayRect
      rule (w = (DW+1)/(MAGH+1), h = (DH+1)/(MAGV+1), h > 640 halved, INT && FFMD halves h and
      y), picture read at (DBX + i, DBY + j) of DISPFB (Play! ignores DBX/DBY; every target has
      them 0). One circuit: its picture. Both: circuit 1 blended over circuit 2 or BGCOLOR
      (SLBG) with a = ALP (MMOD) or min(2 * pixel alpha, 255) on a 255 scale - inferred, no
      allowed source states it, no target enables both circuits. **Output resolution: the CRT
      size Play! presents, 640 x 448 (NTSC)**, reached by an exact-integer bilinear resample at
      pixel centres with clamp-to-edge (Play!'s present pass samples GL_LINEAR too); a 640-wide,
      448-line picture (every gsKit NTSC example) is copied unchanged. So recomp and oracle
      frames are compared with no resampling in ssim.py. PAL/480p/HD canvas sizes need the
      kernel's SetGsCrt record, which kernel.cpp does not expose yet (and the clock is NTSC
      only, #20); until then the canvas is always 640 x 448.
    - **`--dump-dir <dir>` / `--dump-frames a,b,c`** (main_stub). A second frame observer
      (`events_set_display_hook`, called right after the state-hash hook for the same VBLANK
      starts) writes `frame_NNNN.png` (N = the VBLANK start number, %04llu) at the first safe
      point at or after VBLANK N - the instant `--frames N` stops at. **recomp frame_N is
      compared with Play!'s frame_{N+1}** (#28). An idle jump over several fields writes the
      same picture under each number. PNG writer: own code (recomp/png.h), RGB8, stored deflate,
      CRC-32/Adler-32, no metadata chunks, so the bytes are a pure function of the pixels (no
      new dependency, no LICENSES.md row); 861 KB per frame.
    - **Determinism hash.** ps2/state_hash.h gains item 6, "GSM1" + the 4 MB VRAM + 20 u32 of
      transfer state; state_hash_test's byte count follows (expectation updated, not removed).
      Expected hash values of samples/autotests are not frozen; run-to-run equality holds.
    - **ps2autotests gs/\*.** The submodule has two GS tests, label and signal; they print
      SIGLBLID/CSR.SIGNAL, not VRAM, so they are not added to the conformance set (they exercise
      M2.3's register file). Run by hand in interp mode, both match their .expected (modulo the
      CRLF of the Windows submodule checkout).
    - **Tests.** tests/unit/gs_memory_test.cpp, gs_transfer_test.cpp, gs_display_test.cpp (also
      the PNG encoder), state_hash_test (item 6), ctest `e2e_frame_dump` (graph.elf to
      `--frames 4`: frame_0001-0004.png of the exact stored-deflate size, byte-identical run to
      run, `--dump-frames 2,4` writes exactly those). By hand, with M3.3's UCAB change from the
      working tree: png-texture (CT32), fb and clutcsm (T8) run to frame 60 and their uploads,
      read back through the display path pointed at the texture buffers (a scratch-only hook),
      show the source image unscrambled; the dumped frames themselves are black, because these
      examples upload into texture memory and only drawing (M3.5) writes the frame buffers.
30. **UCAB alias decode, fixed CD clock, LOADFILE against an HLE module table, padman in both
    libpad protocols, an empty rom0: device (M3.3).** Runtime ABI 6 -> 7 (memory decode rules
    are ABI per recomp/abi.h; Ctx unchanged). docs/gskit-baseline.md "Status after M3.3" has the
    re-baseline.
    - **Address decode (runtime/include/recomp/mem.h).** ps2tek's EE map plus ps2sdk's
      `_InitTLB` mapping, by the top four address bits: 0x0/0x2/0x8/0xA fold with `& 0x1FFFFFFF`
      onto RAM (the unchanged fast path: one mask, one compare, tried first); **0x3 (UCAB) is
      RAM, `addr & 0x0FFFFFFF`, all 32 MB, as Play! maps it; 0x32000000.. is unmapped, never
      I/O**; 0x7 scratchpad window as before, its rest unmapped; only 0x1/0x9/0xB reach MMIO
      (below the BIOS window); 0x5/0xD/0xF are now unmapped (they folded onto MMIO). 0x4/0x6/
      0xC/0xE still fold onto RAM as at M0: ps2sdk maps nothing there, and rejecting them would
      cost the fast path a compare. The UCAB and segment checks are only reached off the fast
      path. The interpreter's fetch uses the same helper. The emitted code calls the helpers,
      so the hello golden is unchanged. Tests: mem_test (every alias, every width, 128-bit,
      straddles, VU0 memory not reached through 0x31000000/0x5/0xD/0xF/0x7, fetch pointers).
    - **DMAC addresses (dmac.cpp).** Bits 29-30 of MADR/TADR/tag ADDR are no longer decoded
      (PCSX2's dmaGetAddr masks with 0x1FFFFFF0), so 0x2xxxxxxx reaches RAM. A UCAB 0x3xxxxxxx
      address becomes 0x1xxxxxxx on the DMAC bus, which is not RAM (logged once with a hint).
      gsKit subtracts 0x30000000 itself before writing MADR/TADR. Play! would take it as RAM;
      PCSX2 and the physical-address rule say not. Test in dmac_test.
    - **HLE server registry (iop/rpc_servers.cpp).** One table of every HLE server. fileio,
      iopheap, loadfile (0x80000006) and cdvdfsv S-commands (0x80000593) are registered at
      boot, because a booted IOP runs them. The others become bindable only when LOADFILE loads
      their module; before that a bind answers NULL, logged as "RPC server of a module that is
      not loaded".
    - **cdvdfsv S-commands.** READCLOCK (1) answers result 1 and a fixed sceCdCLOCK in BCD:
      2000-01-01 00:00:00 (the same instant as the host: timestamps, #22), stat 0. The PS2 RTC
      keeps JST, so ps2time() starts every run at 1999-12-31 15:00:00 UTC. Any other S-command
      answers result 0 (its failure / SCECdNODISC value) and is logged once. There is no wall
      clock (#26).
    - **LOADFILE.** MOD_LOAD and MG_MOD_LOAD look the file name up in the HLE module table:
      the device and the directory are stripped, and so is a `;1`. Bare names match only on
      rom0:/rom:; `.irx` names match on any device. The table: sio2man
      (SIO2MAN/XSIO2MAN/sio2man.irx), padman = rom0:PADMAN (the old protocol,
      0x8000010F/0x8000011F), and xpadman (XPADMAN, padman.irx, freepad.irx, xpadman.irx; the
      new protocol, 0x80000100/0x80000101). A table module "loads" whether or not the file
      exists, because its bytes are never read. The answer is a fresh id (from 0x20; a second
      load gives the same id) with modres 0 (MODULE_RESIDENT_END), and the module's servers are
      registered.
      - **Any other module fails with KE_NOFILE (-203)**, logged once per path. This is the
        IOP's answer for a missing module file (ps2sdk modload), so every caller already
        handles it (modetest prints "sifLoadModule ... failed"). Claiming success would leave
        the caller binding a server that never appears, which ends in the RPC-livelock stop
        (exit 248) with no hint of the cause.
      - SET/GET_ADDR poke IOP RAM. SEARCH_MOD_BY_NAME finds loaded HLE modules or answers
        KE_UNKNOWN_MODULE. GET_VERSION answers 0x30303133. ELF_LOAD, MOD_BUF_LOAD, STOP,
        UNLOAD and SEARCH_BY_ADDRESS answer KE_ERROR, logged once. mcman/mcserv and
        libsd/audsrv are M4 table entries.
    - **padman (iop/padman.cpp, input side ps2/iop/pad.h).** Both protocols of ps2sdk's libpad
      (which binds the new id first, then the old one) are served, told apart by the command
      word. Reply words and the EE pad-area layouts (64-byte halves for the old protocol,
      128-byte for the new one, plus INIT's open-slot area) follow ps2sdk libpad and its open
      padman IRX.
      - **The device model.** Port 0 has a DualShock 2: mode table {4, 7}, digital (0x41) after
        OPEN, SET_MMODE to DualShock (0x73) with lock handling, pressure mode (0x79) after
        SET_BTNINFO, button mask 0x3FFFF, 2 actuators (motor values ignored, logged once).
        Port 1 is empty (DISCONN). There is no multitap: slot > 0 fails to open.
      - **The pad areas.** OPEN writes both halves at once, so the pad is STABLE immediately,
        as in Play!. From then on, at the first safe point of every field (VBLANK start is
        always an event; `sif::iop_sync` is called from events_service and
        events_idle_advance), padman writes the other half with frame + 1, state STABLE,
        reqState COMPLETE and data {0, mode, buttons active-low, sticks 0x80, pressure}. A
        reqState BUSY that libpad writes into the newer half after SET_MMODE and friends
        therefore completes one field later, which is the handshake libpad's waitPadReady loop
        needs.
      - **Input for M4.** `pad::set_button_source(fn, user)`: fn(port, field) returns the
        pressed mask in libpad's PAD_* bits. It is asked once per port per field, so a scripted
        source is a pure function of the virtual clock. The default is nullptr: nothing
        pressed. The source survives kernel_reset (it is configuration, like the SIO sink).
    - **rom0: is an empty device (iop/fileio.cpp).** Every rom0:/rom: name is -ENOENT (was
      -ENODEV). The ROM device exists on every PS2 but there is no BIOS image, and -ENOENT is
      how ps2sdk callers expect a missing file to fail. `open("rom0:FONTM")` now fails that
      way. gsKit prints "Failed to open FONTM from ROM0" and carries on without the ROM font;
      Play!'s HLE BIOS has no FONTM either. fontm and pixelperfect need a gate decision at
      M3.6. The fileio_test expectation for rom0:ROMVER changed from -ENODEV to -ENOENT (#24's
      assertion; the behaviour is now modelled, nothing was deleted).
    - **gsKit re-baseline** (interp, 120 frames, deterministic). All 20 exit 0. Not one
      unhandled MMIO line, unknown RPC server or unknown syscall remains.
      - 13 flip their 120 frames, so every queue reached FINISH: basic, bigtex, clut, clutcsm,
        cube, fb, font, fontm, png-texture, texstream, textures and modetest* (116-120).
      - vsync returns from main at frame 112.
      - The hires trio (coverflow, fhdbg, hires) wait for GS HSINT (GS item 15). coverflow
        first spins on its missing assets, like atlas.
      - atlas and coverflow spin in gsKit's `_blockAlloc` after a failed image load. The
        failed load leaves PSM 5, so `gsKit_texture_size` returns -1; that is gsKit's own
        behaviour on a missing file.
      - alpha and pixelperfect spin in the same allocator although their images load; the
        cause is not identified yet (follow-up).
    - **Gates.** INTERP_FLOOR 23 (23/24) and samples FLOOR 10 (10/10, interp, 3 runs each,
      frozen expecteds) hold in `make check`.
31. **Emulator sources may be read for behaviour only; PCSX2 included (2026-09-23).** CONTRIBUTING.md
    rule 2 allows open-source emulators under their licenses; earlier task descriptions had been
    stricter ("never PCSX2"), and M3.3 consulted PCSX2 for one fact (the DMAC ignores address bits
    29-30). The fact is kept with its citation. Policy from here: Play! (BSD-2) and PCSX2 (GPL) may
    be read to learn hardware behaviour; no code, tables or non-trivial structure is copied from
    either (recomp was all rights reserved, #25; MIT since #70); every consultation gets a LICENSES.md
    reference-only row. ps2emu's source rule is its own and does not apply here.

## 2026-10-04 — paused (cleanup only)
32. **CI runs on a self-hosted runner with the toolchain baked in (2026-10-04).** GitHub-hosted
    runners stopped starting this private repo's jobs (an account billing problem, runs
    37176655164 and 37218172481). Local CI was chosen. The obvious runner, a container with the host Docker socket so the job can
    `docker build` recomp-build as before, was refused as a security weakening: a job could
    drive the host's Docker. Instead the runner image is built FROM recomp-build (pinned
    ubuntu:24.04, gcc-13, clang-18, mingw-w64) plus the Actions runner
    (built and run as a local container), so the job runs
    `make check` directly in the same toolchain the local gate uses. Jobs run as an unprivileged
    `runner` user with no sudo, which cannot read the registration PAT held by PID 1. `JOBS=3`
    and one check at a time, as on the host (shared 16 GB Docker VM). Cost: the runner image
    must be rebuilt after any build.Dockerfile change, or CI tests the old toolchain. First run:
    37219891590 on 487c1c1, RECOMP_CHECK_OK in 3 min.

## 2026-10-13 — M3 resumed
33. **M3 gate scope, decided when resuming (2026-10-13).** (a) fontm and pixelperfect
    stay in the SSIM gate and are compared as rendered: `rom0:FONTM` is BIOS data that neither
    recomp nor Play!'s HLE BIOS has, so both sides lack the FONTM text and nothing is excluded.
    (b) If Play!'s reference frame turns out unusable for a hires example (coverflow, fhdbg,
    hires, modetesthires: the examples warn emulators show only part of the screen), the M3.6
    review records a per-example gate decision here (e.g. compare only the region Play! shows)
    instead of opening a blocker. (c) Each green commit is pushed to origin/main, fast-forward
    only, so CI on the self-hosted runner re-checks every step.

34. **GS interrupts from HSINT/VSINT, GS busy time, video modes; amends #20 and #23 (M3.5c).**
    - **#23 amended: HSINT and VSINT raise the GS interrupt (INTC line 0).** Level semantics
      behind the INTC latch: the line rises when the CSR bit is set and its IMR mask bit (HSMSK 10,
      VSMSK 11) is clear - at the event, or when a mask is lifted while the bit is still set (IMR
      writes and GsPutIMR sync before and after the change) - and once per bit until the guest
      clears it (a handler that does not clear the bit sees no second interrupt). Needed, not
      chosen: gsKit's hires code unmasks HSINT ~5M cycles after the first scanline and its first
      handler call only happens if the already-set bit raises the line. SIGNAL/FINISH/EDWINT keep
      their edge-at-the-event rule (#23).
    - **IMR resets to 0xFF00** (everything masked, as init_scr and the BIOS leave it) instead of
      0: with 0 every HSINT/VSINT would interrupt a guest that only unmasks FINISH
      (`GsPutIMR(GsGetIMR() & ~0x200)`). state_hash_test used 0xFF00 as its "changed IMR" value;
      it uses 0x7F00 now (same check). The edges are clock events
      (`gs::irq_next_cycle` in `hw::next_event` / `next_line_event(0)`, so idle guests wake for
      them; `kNever` while both are masked or pending), raised by `gs::irq_sync` from `hw::sync`.
      CSR.HSINT counts scanlines of the field from its VBLANK start (262 NTSC, 312 PAL, 524 480p,
      562 1080i, last one always before the next VBLANK start), so gsKit's hsync_count (reset by
      VSINT) is the CRTC line; timers and alarms keep the free-running H line count.
    - **GS busy time (new).** A drawing kick that produced pixels keeps the GS busy for
      16 + ceil(pixels / 8) EE cycles from max(busy_until, cycle of the data): 16 pixel pipelines
      at BUSCLK (ps2tek), 8-BUSCLK primitive setup; textured = untextured; host->local transfers
      are bus-bound and already charged by the DMAC (2 cycles per qword). A GIF DMA completes at
      max(start + 16 + 2Q, busy_until) (GIF FIFO back-pressure), so CIS/STR and the FINISH/SIGNAL it
      carries lag the drawing. No FIFO depth, no per-vertex cost. Pixels are counted by
      `gs::draw_pixels()` (draw.cpp: one counter in `plot`). vsync.elf now returns from main at
      frame 112 (as on Play!) after 4752 scenes in 50 PAL vsyncs and 5219 in 60 NTSC vsyncs
      (Play!: 23686 / 20480: Play! does not model GS time, so its counts are host speed; ours is
      the hardware fill model, ~5x fewer, same order).
    - **#20 amended: the clock is no longer NTSC-only.** SetGsCrt(interlace, mode, ffmd) writes
      SMODE2 INT/FFMD (Play!'s SetCrt) and selects a timing by `mode` (ps2/clock.h table: NTSC,
      PAL 50 Hz / 625 half-line pairs, VGA 0x1A-0x4B with VESA rates and lines, 480p/576p/720p,
      1080i, DVD aliases). The clock is piecewise: a switch to a different timing starts a segment
      at the call cycle; VBLANK/H-line/HSINT counts continue, the new field phase starts at the
      switch, past cycles stay exact. The same timing is a no-op, so programs that only call
      SetGsCrt with NTSC see the unchanged M2 clock (hashes, `--frames` stop cycles). The
      `interlace` argument does not change the timing (NTSC 240p's 262 lines is not modelled).
      An unknown code keeps NTSC. Field rates are the nominal ones (60000/1001 for the 60 Hz
      consumer modes, 720p included); VBLANK lengths are total - active lines (PAL 25 and NTSC 22
      are guesses within ps2tek's range). `hw::reset` returns the clock to NTSC.
    - **CRT canvas** of `display_frame()` follows Play!'s GetCrtWidth/Height: 640x448 NTSC and
      every mode Play! has no entry for (720p, 1080i, most VGA: its switch falls through to NTSC),
      640x512 PAL, 640x480 VGA 640@60/75, 720x480 480p.
    - **`_GetGsDxDyOffset` stays unimplemented** (syscall 0x80 absent; GetSyscallHandler = 0):
      the real offsets live in BIOS data (no BIOS, rule 2) and Play!'s HLE has none, so gsKit
      keeps its own per-mode table (it skips the call when the handler is missing).
    - **`_blockAlloc` spin (alpha, pixelperfect, atlas, coverflow): root cause was in the
      harness, not in recomp's emulation.** `recomp build`'s profile runs had no `--host-dir`,
      so the profile round (and its trace.json, the source of the "frames drawn" counts) ran
      without the example's files: gsKit's `gsKit_texture_*` loader fails, leaves PSM 5 / size
      -1 and `_blockAlloc(0xFFFFFFFF)` loops forever, exactly as it would on hardware. With the
      files (run by hand with `--host-dir`) alpha, pixelperfect and atlas already drew 118-120
      frames before this change; coverflow stopped at the first hires pass (HSINT). Fix:
      `recomp build --host-dir <dir>` passes the directory to every profile run
      (`LoopOptions::profile_args`, as the samples runner already did).
    - **Profile timeout.** vsync's 120-frame profile round now takes longer than the profile
      runner's 120 s wall cap (it draws ~10k full-screen scenes), so `recomp build vsync.elf
      --profile-frames 120` fails after linking; use `--profile-frames 30` for it (the binary
      itself runs the 112 frames in ~190 s).
    - **Acceptance (runs/t43/gskit.sh, frames from the build's profile trace, hires examples
      from dma_to_gs_thread's once-per-frame vsync SignalSema, runs/t43/frames.py).**
      alpha 119, pixelperfect 120, atlas 118, coverflow 120, fhdbg 119, hires 120, modetest 116,
      modetesthires 116 frames drawn of 120 (table in the M3.5c commit message).
    - **Open after M3.5c:** the PAL/NTSC VBLANK line counts and the VGA rates are unpinned
      choices (review at M3.6); vsync's rasterization wall time (~190 s for 112 frames) is
      over the profile runner's 120 s cap, so a default `recomp build vsync.elf` fails until
      the rasterizer is faster or the cap is reconsidered.

35. **Two more Play! oracle patches: presentation follows the CRT size, PSMCT24 across IMAGE
    packets (2026-10-13, M3.6).** Both fix the reference, not recomp; both are behaviour Play!
    gets wrong against the GS model in ps2tek, found while diagnosing gate failures.
    - **Patch 3, `docker/oracle/play-crt-present.patch` (host-side presentation only).** Upstream
      sets the libretro presentation window to the CRT size once at init, so after SetGsCrt to PAL
      (640x512) or 480p (720x480) Play! drew the picture off-centre into a stale 640x448 window (PAL
      32 rows down, 480p 40 columns left / 16 rows down: vsync's PAL part, pixelperfect), and the GS
      thread presented at the size the EE thread had set *later* (vsync's Play! frame 52 was the
      PAL picture squeezed to 640x448). The window now follows the current CRT size before each
      flip and the presentation size follows SetCrt in GS command-queue order. Emulation, timing
      and GS RAM are unchanged; EE timing switches at the SetCrt call, as upstream.
      `tools/oracle/run.sh --all-frames`: when retroarch (which is never told about the size change)
      nearest-scales a non-640x448 frame K into its 640x448 window, the self-check accepts the
      screenshot iff it is exactly that nearest scaling of the core's dump; frame K is then the
      native-size dump and the screenshot is kept as `frame_KKKK.retroarch.png`.
    - **Patch 4, `docker/oracle/play-ct24-packet-carry.patch`.**
      `CGSHandler::TransferWriteHandlerPSMCT24` restarted the 3-byte grouping at every GIF IMAGE
      packet; gsKit sends 0x7FFF-qword packets (3 * 174757 + 1 bytes), so bigtex's texels from
      174757 on were rotated (R <- G, G <- B, B <- R). The GS consumes IMAGE data as one stream for
      the TRXREG area; the patch carries the byte phase across calls. recomp's `transfer::hwreg`
      was already right. Packets that are multiples of 3 bytes are unchanged. Measured before the
      patch (M3.5b, 3ee3e7f): bigtex vs unpatched Play! 0.85 SSIM (the rotated texels plus a frame
      phase); after it 0.998606 (gate min, offset +0).
    - Acceptance: `gmake oracle-image` (all four patches apply at 83700b2c; patch 4 at offset +3
      after patch 3), `gmake oracle-smoke` -> ORACLE_SMOKE_OK (graph v2 == v1, hello/alu stdout
      unchanged). New core sha256 104b049c..., patch hashes in LICENSES.md / TARGETS.md. The patch
      set hash is part of every gate oracle KEY, so the gate's Play! cache refreshes once.

36. **gsKit gate: onset alignment instead of a fixed +1 (2026-10-13, M3.6; amends the frame
    alignment rule of docs/oracle.md for the gsKit gate).** The +1 rule (recomp frame N vs Play!
    frame N+1) holds only while the guest's boot costs the same virtual time on both sides. It
    does not once the guest loads files or inits a pad: Play!'s EE idle heuristic
    (Ee_IdleEvaluator SEMACHECKER: 100 WaitSema/SignalSema on one semaphore with no interrupt in
    between counts as idle) throttles libpng's malloc/stdio-lock phases by 7.8-11 M EE cycles; its
    fileio RPCs cost 3-10 k cycles each where recomp's HLE costs 0; and its padman answers
    padInfoMode with 0 modes, so modetest skips the DualShock setup recomp (and real padman) spend
    fields on. That is Play!'s HLE cost model, not a recomp bug, and recomp has no hardware
    reference for those costs either, so the fix belongs in the gate, not in recomp's timing.
    Rule: offset = Play!'s first non-flat frame minus recomp's first non-flat frame (the first
    picture the guest shows), accepted in [-3, +5], else +1 with a note; recomp frame N is compared
    with Play! frame N + offset over 120 frames from the first recomp frame whose partner exists.
    recomp runs 125 frames, Play! 126, so every accepted offset still compares 120 frames. The
    offset is a column of summary.tsv/.md, so a timing change on either side still shows. Measured
    by diag-a: png-texture +3 (min 0.999955), texstream +3, textures +2, modetest -2 (0.999869),
    atlas +3 (0.999976), fb +2 (0.999925); basic and clut unchanged (+1). Risk: a real timing
    regression that shifts the first picture by up to 4 frames is absorbed; the offset column is
    the check for that.

37. **gsKit gate: a program that exits early is compared up to its exit frame (2026-10-13, M3.6).**
    If the recomp run returns from main with exit 0 before `--frames` (VBLANK E = frames dumped,
    no "--frames N reached" line) and Play!'s stdout has as many lines as recomp's (it reached the
    same end of the program; the counts inside vsync's lines differ because Play! does not model
    GS time, DECISIONS #34), the gate compares recomp frames up to E instead of requiring 120.
    vsync.elf: E = 112 on both sides. Frames after E do not exist on recomp; Play! keeps
    presenting its last picture, which proves nothing.

38. **SignalSema / iSignalSema zero the 0x2A0 bytes below the caller's $sp, as Play! does
    (2026-10-13, M3.6). Flagged for review.** gsKit fontm reads an uninitialised
    `GSTEXTURE.ClutStorageMode` on main's stack (0x01FFEC54). On recomp a 1 left there by a
    pre-main sceSifCallRpc made TEX0 CSM2, so the text sprite blended away (fontm SSIM ~0.75).
    Play!'s `CPS2OS::sc_SignalSema` (PS2OS.cpp ~2733) zeroes the 0x2A0 bytes below $sp on every
    SignalSema/iSignalSema (its comment: a game-compatibility measure, the kernel saving the
    caller's context there). `sys_signal_sema` (syscalls 0x42 and -0x43) now does the same.
    **The real-hardware value is unknown**: the real kernel switches to its own stack, so what
    hardware leaves at that address depends on whatever last wrote the guest stack, which is not
    modelled. This matches the oracle's documented HLE behaviour, not a known hardware behaviour.
    It makes recomp agree with Play! on a guest that reads uninitialised stack; if "unknown stays
    unknown" is preferred, revert it and record fontm as a per-example gate decision instead.
    With it fontm's min SSIM is 0.998634 (diag-b); basic and clut frames were byte-identical.

39. **Display rectangle: DH above 640 is halved only above the video mode's own line count
    (2026-10-13, M3.6; amends the M3.4 display model).** recomp copied Play!'s "huge DH" rule
    (h > 640 -> h / 2) for every mode, which showed only the top half of gsKit's 720p (DH 719)
    and 1080i (DH 1079, frame mode) pictures. Now h is halved only when it exceeds max(640, the
    mode's frame lines: active half lines, / 2 when progressive; 720p 720, 1080i 1080, VGA
    1280x1024 1024). NTSC, PAL and 480p are unchanged (the old rule still applies). Unit test in
    tests/unit/gs_display_test.cpp. Play! keeps the old rule, so its 720p/1080i frames are not a
    usable reference for this (it also lacks 720p/1080i HSINT timing); see the M3.6 gate notes.

40. **vsync is gated on the sprite-free region 160,160,320,128 (2026-10-13, M3.6; tools/gskit-gate.tsv,
    per DECISIONS #33's per-example rule).** vsync.elf moves a sprite by one step per drawn scene,
    so the sprite's position at a VBLANK depends on how many scenes the GS finished per field:
    recomp's fill model gives ~95 scenes/vsync, Play! (no GS time, host speed) ~470 (#34). The
    sprite therefore sits in different places on the two sides by construction, and full-frame
    SSIM stays at ~0.95 on every frame (after oracle patch 3, onset alignment and the early-exit
    rule: min 0.942772 at frame 108, mean 0.958712, 99 of 112 frames below 0.97). The region
    x 160-479, y 160-287 (inside both the 640x448 NTSC and 640x512 PAL frames) never contains the
    sprite and still shows the background/vsync text the example draws. diag-c measured it at
    min 0.9606 / mean 0.9993 before the oracle CRT fix (frames 2 and 53 were init frames).
    Result (gate run 2026-10-13, t50): vsync still FAILS in the region, min 0.960636 (frame 2) and
    0.960848 (frame 53), mean 0.999290, every other frame >= 0.99: the init frames at the two
    SetGsCrt switches, which onset alignment (offset +1 here) does not cover. No further exclusion
    is recorded; the M3.6 review decides. Revisit the region if recomp's GS timing gets a
    hardware reference (then the full frame is the check). **Superseded by #48** (2026-10-14): the
    region is replaced by a mask of the sprite's travel ring.

41. **Per-scanline display latch while HSINT is unmasked (2026-10-13, M3.6; gs/display.h rule 4).**
    gsKit's hires passes draw each horizontal strip of the field into a VRAM area just in time as
    the beam passes it and reuse that area (3 passes: front, back, depth), so a VBLANK snapshot of
    VRAM mixes strips of different passes (depth-buffer garbage, strip seams). The frame a TV
    shows is assembled per scanline. `gs::latch_flush(t)` (ps2/gs/display.cpp) reads out the rows
    of the displayed rectangle whose scan line is <= the lines elapsed at EE cycle t, counted like
    the GS HSINT (clock::gs_hsints since the field's VBLANK start); the scan line of row j is DY
    (halved when SMODE2 INT = 1, as gsKit's `iYStart`) + j * (MAGV + 1). It is called before every
    VRAM write (XYZ2/XYZF2/XYZ3/XYZF3 kicks, TRXDIR, HWREG; at the later of the data's arrival and
    the GS being free), before a PMODE..BGCOLOR write and at each VBLANK from the frame observer
    (events.cpp), which also publishes the field that just ended (rows still missing are read at
    the VBLANK from VRAM). display_native() uses the published rows and reads any other row from
    VRAM. Only while IMR HSMSK is clear: a program that keeps HSINT masked never latches and keeps
    today's VBLANK snapshot, so the frames of every such example are unchanged (e2e_gskit_frames
    hashes and the 16 non-hires gate examples). A change of the display rectangle in the middle of
    a field drops that field's latch (snapshot). Cost: two clock lookups per kick while HSINT is
    unmasked, one readout of each displayed row per field. Unit test: tests/unit/gs_display_test.cpp
    "per-scanline latch". Result: hires (1080i), coverflow, modetesthires (720p) and fhdbg (1080i)
    show the whole picture with no strip seams and no depth-buffer garbage (review images in
    runs/t51/review/).

42. **References for the four hires examples Play! cannot show (2026-10-13, M3.6; tools/gskit-gate.py
    and .tsv, per DECISIONS #33(b)).** Play! has no 720p/1080i timing and raises only 262 HSINTs
    per field, so gsKit's hires passes never all run there (coverflow and modetesthires are flat
    black, hires shows only the background in the bottom third, fhdbg stays black for 120 frames).
    Their gate rows now name another reference (tsv columns `reference`, `first`; no Play! run, no
    offset, the 120 frames from `first`):
    - modetesthires `analytic:modetesthires`: the example's texture t[j][i] = j * i (320x240 CT32,
      bilinear, clamp) over the 1280x720 sprite, 5 bits per channel with the DIMX matrix gsKit
      sets (4,2,5,3,0,6,1,7,5,3,4,2,1,7,0,6, entry 15 stays 0), then the display resample
      (python port of display.cpp taps) to 640x448. SSIM 0.999361 on all 120 frames (7..126;
      frame 6 is the first picture, 0.28, a partial one). *Source for "entry 15 stays 0"
      (2026-10-14, M3.6d review S2):* gsKit 8ef73d0 `gsKit_init_global` copies the matrix with
      `for(i = 0; i < 15; i++)` (ee/gs/src/gsInit.c:530) into a calloc'd GSGLOBAL (gsInit.c:476),
      so DitherMatrix[15] is 0; `GS_SETREG_DIMX` (ee/gs/include/gsInit.h:808) also writes a literal
      0 for field O (entry 14, DM32), whose matrix value is 0 anyway. Measured: with entry 15 = 6
      (the full matrix) the reference falls to 0.998952 and only 89.6 % of pixels equal recomp's
      (98.9 % with 0), so recomp's frames agree with the source reading.
    - *Shared code (M3.6d review S2):* every analytic reference ends in `resample()`, a port of
      recomp's own display.cpp taps, so a bug in recomp's display resample would be copied into
      the reference and not caught here. What these references check independently is everything
      before the resample (texture decode, filtering, dither, 5-bit store, interlace layout,
      latch); the resample itself is checked against Play! by the 16 Play!-referenced rows
      (640x448 NTSC, 640x512 PAL, 720x480 480p canvases).
    - fhdbg `analytic:fhdbg`: the three stand-in JPEGs' source pictures (tools/gskit-assets.py
      test_card 1920x1080, labels FHD BACKGROUND n) through gsKit_texture_to_psm16 (its dither
      matrix, 5 bits), interlaced-frame layout (the first 540 rows = even lines, what the display
      reads after #39), resampled; each frame is compared with all three and takes the best. The
      JPEGs are decoded by the guest, so this checks the whole path. Window 243..362: recomp needs
      ~180 frames to decode the three images (the example then switches every 60 frames), and
      frame 242 is a genuine tear (strips 1-2 show background 1, strip 3 already background 2:
      gsKit_hires_set_bg rebuilt the passes while the beam was mid-field), 0.962240 against its
      best candidate; every other frame of 190..309 is >= 0.9968. Window result min 0.996792.
      **Amended by #49 (2026-10-14):** the window is 182..301 (from the first picture), the order of
      the three pictures is checked, and the two frames around each switch are named exclusions.
    - hires `analytic:hires`, region 0,0,150,448: the same card (HIRES 1920X1080, seed 7) is the
      example's background; the spinning teapot and the checker boxes cover the rest, so only the
      strip left of the teapot (x < 150 of 640) is compared. Window from 64 (the background
      appears at ~62). min 0.987955 (the teapot's silhouette edge; the rest 0.9976). The other
      77 % of the frame (teapot, checker boxes) is checked only by the regression lock
      `hires-teapot` (#47).
    - coverflow `golden`: tests/golden/gskit/coverflow.sha256, the sha256 of each PNG of frames
      10..129 (recomp's own output, both PNG writers are deterministic), reviewed by eye against
      examples/coverflow/coverflow.c: covers 315 wide at 340 spacing, scrolling 5 px/frame, a 25 %
      reflection under the 75 % line, black elsewhere, no strip seams (runs/t51/review/). A
      regression lock, not a proof: an analytic picture would need the scroll phase of every frame.
      Since #47 a missing golden is an error (only `compare --update-golden` writes one) and ctest
      `e2e_gskit_locks` checks this lock in `make check`.
    Also fixed: `--dump-frames` wrote the deterministic hash to a file named by its own frame list
    (the option shared the --hash-out branch); that failed with exit 3 for lists longer than a
    file name. --hash-out alone sets the path now; --dump-frames still implies --deterministic.

43. **pixelperfect draws only the white clear and matches Play!; hardware unverified. Gated as
    rendered with a colour-change onset (2026-10-13, M3.6; per DECISIONS #33(a); heading reworded
    2026-10-14, M3.6d review B2).** Both sides show one flat colour per frame
    (black init, then white). Cause, from a GS register trace of recomp's run: the PNG sprites are
    drawn, with alpha 0. 128x128.png and 132x132.png are RGB PNGs, so gsKit loads them as PSMCT24;
    gsKit_init_screen (8ef73d0, gsInit.c) writes TEXA(TA0 0x00, AEM 0, TA1 0x80); the sprites' TEX0
    has TCC 1 (RGBA) and TFX modulate, and pixelperfect turns PrimAlpha on with ALPHA(0,1,0,1,0) =
    (Cs - Cd) * As + Cd. A CT24 texel's alpha is TA0 (ps2tek TEXA), so As = 0 and every sprite
    pixel blends to Cd: the white the frame was cleared to. Proof: forcing TA0 to 0x80 in a scratch
    build (not kept) shows all five sprites with the line-pattern cards correctly placed (nearest,
    bilinear, 350x350 magnified) inside the 704x480 480p picture. FONTM is not the cause: its failed
    load leaves the GSFONTM zeroed (offset_table NULL), so fontm_print binds a 0x0 texture (PSM 0, a 0x0 TRXREG upload)
    and draws black 13 px glyph sprites with CLAMP/UV read through the NULL table; they leave no
    visible pixel (every frame is flat white on both sides). Play! agrees pixel for pixel. Nothing to fix in recomp.
    Gate: compared as rendered. Onset alignment (#36) found no non-flat frame on either side and fell
    back to +1, which compared recomp's first white frames 3-4 with Play!'s last black ones (4-5):
    recomp enters the main loop at frame 3, Play! at frame 6 (libpng load time, #36). New fallback
    rule: when neither side shows a non-flat frame, the onset is the first frame whose flat colour
    differs from frame 1's on each side (same [-3, +5] window, else +1). pixelperfect: recomp 3 /
    Play! 6, offset +3, min 1.0. It is a vacuous pass (the summary says every compared Play! frame is
    one flat colour). That recomp and Play! agree is measured; that a PS2 shows the same is a reading
    of ps2tek's TEXA rule, not a hardware observation. The extra row pixelperfect-rgba (#47) gives
    the example RGBA stand-ins whose cards do draw.

44. **vsync: the first two frames of each video mode are not gated (2026-10-13, M3.6; tsv column
    `settle`, per DECISIONS #33's per-example rule).** With the region of #40, vsync failed only on
    frames 2 and 53 (0.9606), the second field after each gsKit_init_screen. Trace (DISPFB2, FRAME_1/2
    and VBLANKs in recomp's run): vsync's VSINT handler shows the *active* buffer
    (gsKit_display_buffer uses ScreenBuffer[ActiveBuffer], the buffer FRAME points at), and the main
    loop only switches buffers after it sees CSR.VSINT. In steady state the handler shows buffer X at
    VBLANK N, the loop finishes its scene into X within 20-60 k cycles and moves to the other buffer,
    so field N..N+1 scans a finished X. After gsKit_init_screen the order differs: init's sync_flip
    sets DISPFB2 and FRAME to the same buffer at VBLANK 1 (PAL; VBLANK 52 for NTSC), and render_frame
    then redraws that same buffer (white clear, shapes, then the oneshot sprites, ~95 scenes per
    field on recomp's fill model) for the whole field it is scanned in. On a PS2 that field is a tear
    whose content depends on where the GS is in each scene as the beam passes each line. recomp
    (VRAM at the VBLANK, pixels written at kick time while the EE waits out the GS busy time after
    the persistent queue) shows the persistent-only scene at frame 53 and the full scene at frame 2;
    Play! (no GS time) shows the persistent-only scene at its frame 3 (= recomp 2) and the full scene
    at 54 (= recomp 53). Neither is the hardware picture and neither model can be: it needs per-pixel
    GS timing against the beam. The first field of a mode (frame 1, frame 52: init's picture, no
    drawing during the field) is well defined and agrees (52 vs 53: 1.0). Rule: a gate row may set
    `settle` K; the first K recomp frames of each video mode (frame 1 and every frame whose canvas
    size differs from the frame before) are compared and written to ssim.tsv (marked `settle`) but
    not gated, and the summary names them. vsync: K = 2, frames 1, 2, 52, 53. Not a global rule:
    every other example flips a finished buffer from its first frame on. Revisit if recomp gets a
    per-scanline readout for programs that keep HSINT masked (#41 latches only while HSINT is
    unmasked).
45. **BC0x is translated: CPCOND0 through ps2::dmac::cpcond0 (2026-10-14, M3.6c; src/emit/emit.cpp).**
    The emitter handed every BC0F/BC0T/BC0FL/BC0TL over to the interpreter ("no CPCOND0 yet", M1);
    the interpreter has tested CPCOND0 since M2.3. gsKit's queue execution waits for DMA with libdma's
    dma_wait_fast (`sync; sync.p; bc0t; bc0t; bc0t; bc0f` loop), so with the hand-over every wait ran
    interpreted. Measured in the translated gsKit gate: coverflow (main.isra.0's wait loop at
    0x103400) sat at a fixed point of 50.16% (21.19 M of 42.51 M cycles interpreted, nearly all in
    that loop and the block after it), hires 95.68%, alpha 98.64%, basic 98.97%. Now branch_cond
    renders `ps2::dmac::cpcond0(ctx)` (the interpreter's function, same sync to ctx->cycles at the
    call), the BC0xL exclusion in likely_slot_guard is gone, and a TU that has a BC0x includes
    ps2/dmac.h itself (not gen_support.h, so the other TUs' text and objects stay unchanged and
    rebuilds are incremental). After: coverflow 99.53%, hires 99.96%, every other example 99.6-100%;
    translated gate 20/20, the e2e_gskit_frames hashes (interp) and all 13 ctest tests unchanged.
    As with loads from DMAC registers, the condition is read at the block's start-cycle (the
    block's cycles are added after it, #20); the back-edge poll keeps the wait loop advancing.
46. **gsKit cross-host check and the gate's emitted-code job cap (2026-10-14, M3.6c).**
    `tools/gskit-cross.ps1` (host) + `tools/gskit-cross.sh` (build container) repeat M2's cross-host
    rule (#24-#31: hash.json byte-identical across hosts) for the gsKit examples: the example is
    built for x86_64-windows into the gate's `--out` dir with the gate's flags (so a translated
    build starts from the gate's converged inventory and the .exe is cross-linked from the same
    emit as the Linux binary), the Linux binary of that build runs `--headless --frames 120
    --deterministic --hash-out --dump-dir`, and the .exe runs natively with the same flags on a
    fresh copy of the host dir. Pass = both exit 0, hash.json byte-identical and every frame PNG's
    sha256 identical. `RECOMP_JOBS` (env, passed by tools/gskit-gate.sh) gives `recomp build
    --jobs` for the gate's builds; unset keeps recomp's default 3. Translated gsKit builds compile
    500-2300 emitted TUs (image.cpp 9 MB, one 3.3 MB function in the gsKit-linked examples): at
    JOBS=2 on a shared VM, 8-50 min per example cold, 20-40 s warm; long builds were advanced by
    repeated runs under a wall cap (ninja keeps finished objects).

## 2026-10-14 — M3.6d review-fix batch
47. **Extra gate rows, a pixelperfect with RGBA stand-ins, the hires teapot lock, golden files are
    never written implicitly (2026-10-14, M3.6d review B2/B3/B4; tools/gskit-gate.py and .tsv).**
    - **Extra rows.** tsv column 7 `options`; `elf=<example>` makes a row that runs that example
      under another name (host dir `host/<name>` if it exists, else the example's; same build dir,
      `--out <root>/<elf>`, so rows of one ELF run one after another). Rows: `pixelperfect-rgba`,
      `hires-teapot`. The summary has 22 rows: the 20 examples, then these two.
    - **pixelperfect-rgba (B2).** tests/elf/bin/gskit/host/pixelperfect-rgba/{128x128,132x132}.png:
      own RGBA (colour type 6) cards from tools/gskit-assets.py `pixelperfect_card` (1-px vertical
      lines, 1-px checker, 1-px horizontal lines, the size, a 1-px green line; the 132 card has the
      2-px red border the example maps away). Every pixel has PNG alpha 0, because gsKit's PNG
      loader stores `128 - A * 128 / 255` as the texel alpha (gsKit 8ef73d0
      ee/toolkit/src/gsToolkit.c gsKit_texture_png, the RGB_ALPHA branch): PNG alpha 0 is GS alpha
      0x80, which ALPHA(0,1,0,1,0) needs to show the card (an opaque PNG would blend away exactly
      as the RGB one does, #43). Result: all five sprites draw on both sides (nearest, bilinear,
      350x350 magnified; runs/gskit-gate/interp/pixelperfect-rgba/recomp/frame_0030.png). Against
      Play! (oracle run with that host dir, offset +3, stdout equal): frames 62-120 (the example's
      0.0 offset phase) 0.998982 (min); frames 3-61 (its -0.5 "pixel perfect" phase) 0.944956, 59 of 120
      below 0.97, in both modes. Reading (pixel probes, runs/m36d/exp6-8.py): vertically both
      renderers move the card and its texels up one row at Y - 0.5; horizontally they disagree about
      which column a half-pixel sprite edge and its texels land on (1-px line patterns in opposite
      phase, e.g. x 30, y 40: recomp 173, Play! 82 after the 704 -> 720 resample). In both renderers
      the bilinear cards are blurred in the -0.5 phase and sharp at 0.0, the reverse of what the
      example's comments say the -0.5 offset is for, so neither may match hardware. ps2tek states no
      rasterization or sampling-point rule (checked 2026-10-14), so which side is right is unknown.
      **The row is `gate=no`:** measured and shown in every summary with its real result (FAIL),
      not counted in the verdict, because it is a new check of an open question, not one of the 20
      gsKit examples. Question Q9. The original pixelperfect row is unchanged (#43).
    - **hires-teapot (B4).** A golden-hash lock on hires's frames 64..183, region 150,0,490,448 (the
      77 % of the frame right of the SSIM strip: teapot, checker boxes). With a region, the golden
      hash is the sha256 of the region's raw RGB bytes (with its size), not of the PNG.
      tests/golden/gskit/hires-teapot.sha256 was written by `--update-golden` from the M3.6d interp
      run and reviewed by eye (frame 100: lit teapot, both checker boxes, no seams); translated
      matches. A regression lock only (Q7 default): it proves the teapot does not change, not that
      it is right.
    - **Missing golden = error (B3).** `read_golden` no longer turns a missing or unreadable file
      into "write it from this run": compare exits 1 naming the file, unless `--update-golden` is
      passed, which writes the golden (and the offset lock, #51) from this run and says so in the
      row's note. Checked: with coverflow.sha256 moved away, `compare interp coverflow` exits 1.
    - **ctest `e2e_gskit_locks`** (tests/e2e/gskit_locks.cmake): the gate's own `recomp interp` and
      `compare interp` steps on coverflow and hires-teapot with `GATE_RUNS`/`GATE_BUILD` in the build
      tree; no Play! image (golden rows have no oracle step). 26 s under ASan here. CI checks both
      locks on every commit.
48. **vsync: compared outside the sprite's travel ring instead of the 14 % region (2026-10-14,
    M3.6d review S1; supersedes the region of #40).** vsync.c moves its 150x150 sprite 10 px per
    scene: right while x + 150 < W - 10, down while y + 150 < H - 10, then left to 10 and up to 10,
    so the sprite only ever covers the ring x 10..630, y 10..ymax + 150 with ymax 360 (PAL 512) or
    290 (NTSC 448). Region `mask:vsync` (gskit-gate.py `_mask_vsync`) compares everything outside
    it: the 10-px top, left and right borders and the inside of the ring, 160..480 x 160..ymax (PAL
    320x200, NTSC 320x130). The bottom border is left out: after the switch to NTSC a sprite carried
    over from the PAL path covers rows up to 448. SSIM over several rectangles is the mean over all
    their 8x8 windows (no window straddles the ring). Area compared: PAL 23 % of the frame, NTSC
    18 % (the region: 12.5 % / 14 %). Result: min 0.999991 (frame 54), mean 0.999993, 108 frames,
    both modes (the region gave 0.999990). The settle frames of #44 stay excluded: under the mask
    frame 2 is 0.977162 and frame 53 0.965503, frames 1 and 52 1.0. Kept: the mask passes honestly
    and compares more than the region.
49. **fhdbg: window from the first picture, picture order checked, a named exclusion at each switch
    (2026-10-14, M3.6d review B5; amends #42; tsv option `period`).** The old window 243..362 was
    chosen after seeing frame 242 fail. Now `first` = 182, recomp's first non-flat frame (onset,
    measured on a 370-frame run, runs/m36d/fhdbg.txt), so the window is 182..301. For an analytic
    reference with several pictures the best candidate of each frame is recorded (ssim.tsv column
    `picture n`), and with `period=60` the gate checks the sequence: each switch must go to the next
    picture (1 -> 2 -> 3 -> 1), the frames between two switches must number 60 +- 1, and the window
    must contain the switches its length implies; a violation FAILs the row. This replaces "best of
    three" alone, which accepted any order. The frame before and the first frame of each switch
    (the +-1 band) are compared and listed (`switch`) but not gated: gsKit_hires_set_bg rebuilds the
    passes while the beam is mid-field, so a switch frame can show strips of both pictures, as a TV
    would (frame 242: strips 1-2 picture 1, strip 3 picture 2, 0.962240). The band follows the
    recorded switch, never the SSIM. Measured: switches at 243 and 303, runs of 61 / 60 / 61 frames;
    window min 0.996849 over 118 frames (242, 243 excluded), both modes.
50. **stdout is compared with Play!'s; early exit is opt-in per row (2026-10-14, M3.6d review S4 and
    the stage 7(c) "stdout exact" note).** Every `play` row compares recomp's stdout.txt with
    Play!'s byte for byte (option `stdout=exact`, the default); a difference FAILs the row, and the
    note says `stdout == Play!` or `stdout differs`. Two exceptions, both in the tsv: vsync
    `stdout=digits` (every digit run counts as equal: its lines carry scene counts that depend on GS
    speed, #34) and modetest `stdout=skip` (Play!'s padman HLE answers padInfoMode with 0 modes, so
    its pad lines differ by design, #36). Rows with an analytic or golden reference have no Play!
    run, so their stdout is not compared. Measured: the other 14 play examples and
    pixelperfect-rgba are equal. stage 7(c) "stdout exact" holds for the gsKit gate with these
    recorded exceptions. Early exit (#37) now needs `exit=early` on the row (vsync only) and the
    stdout check to pass (replacing the line-count check), so Play! printed the same lines to the end
    of the program. A row without the option that stops before `--frames` FAILs as "drew N frames".
51. **Gate results are traceable and locked (2026-10-14, M3.6d review B1, S3, S5, S8).**
    - **B1.** The recomp step records in recomp.tsv the sha256 of the recomp binary, `git rev-parse
      HEAD` and `git status --porcelain` (dirty: yes (N paths) / no); compare copies them into each
      row's row.tsv and the summary header, and a summary whose rows come from more than one recomp
      build says so and exits 1. Compare can run in parts (both SSIMs of all rows take ~25 min at one
      process); `gskit-gate.py summary <mode>` assembles summary.tsv/.md from every row.tsv.
      docs/gskit-results.md holds both modes' 22-row summaries of one run on the M3.6d tree.
    - **S3.** Each pair also gets RGB SSIM (`ssim.py`'s `rgb`: mean of R, G, B; the option already
      existed); summary column `min_rgb`. Not gated. Measured: every gated row with an RGB value is
      >= 0.97 in RGB too (lowest hires 0.980865, fhdbg 0.989705, basic 0.991650).
    - **S5.** The oracle cache KEY adds the sha256 of tools/oracle/run.sh and ssim.py and the
      recomp-oracle image id (`$ORACLE_IMAGE`, passed by gskit-gate.sh; the oracle step refuses to
      run without it). All 17 Play! runs were redone once (5-70 s each).
    - **S8.** tests/golden/gskit/offsets.tsv locks each play row's alignment offset; a different
      offset FAILs the row (`--update-golden` rewrites it). Written by hand from the committed M3.6c
      results table, not from the run it checks; pixelperfect-rgba's +3 from its first run.
    - **SSIM cache.** Play!-pair values are cached in runs/gskit-gate/ssim-cache.tsv by (recomp PNG
      sha256, Play! PNG sha256, region), tagged with a hash of ssim.py and the gate functions that
      compute a pair (regions, ssim_rects, pair_ssim, masks), so identical frames in the second mode
      cost nothing.
    - **Review notes, measured.** clutcsm's 0.999990 is a systematic 1-LSB difference: exactly half
      the pixels (the non-zero 5-bit channels of its CT16 picture) are v << 3 on recomp (248, 216)
      and (v << 3) + 1 on Play! (249, 217), every channel; recomp follows ps2tek's 5 -> 8-bit
      expansion with zero low bits, Play!'s +1 comes from its GL presentation. vsync's 0.99999 is
      alpha-blend rounding: (Cs - Cd) * A >> 7 floors on recomp (255 -> 191), Play!'s GL blend rounds
      toward zero (192). Neither is a recomp bug; no threshold moves.
## 2026-10-19 — M4

52. **Development moved to a Linux box (Debian 13), M4 started (2026-10-19).** M4 started and the
    work moved to a Debian 13 machine (24 threads, 93 GiB). GNU make
    is `make` here (#8's `gmake` was the Windows host). CI runs on a containerized self-hosted
    runner there; the earlier runner is retired (#32 otherwise stands: self-hosted only).
    Heavy work takes slots from an optional local lock script (`~/work/heavy-lock.sh`), shared with
    other work on the machine, instead of
    the Docker VM cap of #9; `JOBS` stays 3 by default and may go up to 8 under a build slot. There is no
    WIN_RUNNER on this machine: Windows acceptance (#2, tools/win-accept.ps1) runs on the Windows
    PC. First green here: ec8e8b7, local `make check`
    RECOMP_CHECK_OK in 279 s, CI run 39348174676.
53. **git inside the build container must see the checkout (2026-10-19).** On the Linux box the bind-mounted
    checkout is owned by uid 1000 and the container runs as root, so git refused it ("dubious
    ownership") and `tools/legal-scan.sh` scanned an empty `git ls-files`: LEGAL_OK was vacuous in
    local `make check` here (CI was not affected: the runner owns its checkout). Fix: compose.yaml's
    `build` service sets `safe.directory=/work` through `GIT_CONFIG_*`, and legal-scan fails when
    `git ls-files` lists nothing. The gskit gate's provenance (#51 B1) reads git the same way, so it
    is covered by the same setting.

54. **Pad input: a per-frame script, live host input on Windows only (M4.1).** The input side of
    padman (ps2/iop/pad.h, #30) grows from a button mask to a per-port state {buttons, lx, ly,
    rx, ry}, asked once per port per field with the field number (clock::vblank_starts).
    - **Where it lands.** libpad's `padButtonStatus`: btns always (active low); rjoy_h, rjoy_v,
      ljoy_h, ljoy_v in DualShock / pressure mode, centred (0x80) in digital mode; the 12
      pressure bytes only in pressure mode (0x79; previously also written after SET_BTNINFO in
      digital mode, now only when analog). Same data[32] in both protocols' pad areas.
    - **Pressure follows the buttons: 0xFF pressed, 0x00 released**, not scriptable. No target
      so far needs intermediate pressures (ps2sdk's pad samples only print them), and a separate
      column would make every script line longer. Revisit if a target
      needs analog pressure.
    - **Script format (docs/pad-script.md).** Text, one change per line `<frame> <port>
      <buttons> [lx ly rx ry]`; a line is the port's complete state until its next line (omitted
      axes = centred, neutral before the first line); buttons as `+`-joined names, `none`, or a
      `0x` mask; `#` comments; frames strictly increasing per port; frame = the field number the
      runtime's `--frames` and frame records use, so a line for frame F is read by the guest in
      field F (measured: tests/elf/ee/padscript.c prints "field F"). A malformed file is a usage
      error: message with the line number, exit 2 before the guest starts. Changes rather than
      one line per frame, because real input is mostly holds and a demo of minutes stays short.
    - **The script enters the state hash** as item 7 of ps2/state_hash.h: "PAD1" + the SHA-256
      of the file's bytes (32 zero bytes without a script), in every frame record. Hashing the
      bytes (not the parsed changes) is simpler and errs on the safe side: a comment change also
      changes the hash. Every state hash changes once with this item (no committed golden holds a
      state hash; the samples gate compares runs with each other).
    - **Live input** only when there is no `--pad-script` and the run is not deterministic
      (`--deterministic`, `--hash-out`, `--dump-frames`), only in the Windows binary, only port
      0: XInput controller 0 (XInputGetState from xinput1_4 / 1_3 / 9_1_0 in System32, loaded at
      run time, so a missing DLL means keyboard only) merged with GetAsyncKeyState. The Linux
      binary has no window and no input device, so it has no live input. The binary has no
      window yet, so the keyboard is read regardless of focus. Not run on Windows yet (the Linux box
      has none, #52); win-release cross-compiles it with -Werror.
    - **Runner and tests.** Sample specs take `pad = <file>` (passed to every run and to the
      profile runs of a translated build). New guests: own padscript.c (libpad, rom0:PADMAN,
      .expected derived from the script) and ps2sdk's rpc/pad (old protocol) and rpc/padx
      (XPADMAN) samples, unmodified, each with a script; their .expected are frozen from the
      first interp run after checking every line against the script. samples FLOOR 10 -> 13.
55. **Host make forwards JOBS/BUILD_DIR; `make elf` runs as the host user (2026-10-19).** The host side
    of the Makefile ran `docker compose run --rm build make $@` and dropped every command-line
    variable, so `make check JOBS=8` built with JOBS=3 (a6e1f10's and 1404905's messages say JOBS=8 /
    "build slot" runs; both were JOBS=3) and `BUILD_DIR=build/tN` shared the default trees. It now
    passes JOBS and BUILD_DIR on when they come from the command line. `make elf` ran as root and
    left every rebuilt ELF root-owned and 0755, so a byte-identical rebuild showed 44 modified
    files; it now runs as the host uid:gid and resets tests/elf/bin/**/*.elf to 0644. Measured:
    `make elf` -> `git status` clean.
56. **Doom target: pristine doomgeneric + own GPL-2 PS2 layer; Freedoom fetched, never committed
    (2026-10-19, Q10-Q12; defaults accepted).** Survey: docs/doom-survey.md
    (the ports in TARGETS row 5 carry id's non-commercial DOOM Source Code License). The engine is
    upstream ozkl/doomgeneric at a pinned commit, unmodified, from a pinned archive. Our platform layer
    lives in tests/elf/doom/ under its own LICENSE (GPL-2 text), an explicit exception to the repo's
    all-rights-reserved LICENSE; recomp never links it (guest program under test only), and the
    committed doom.elf stays reproducible from the archive + that directory. Freedoom 0.13.0 is
    fetched pinned by sha256 into an ignored cache by the Doom gate, outside the offline `make check`.
57. **Audio: ps2sdk's audsrv as an HLE RPC server, drained per 512-frame period of the virtual clock;
    WAV dump everywhere, waveOut live output on Windows only (M4.2).** Header ps2/iop/audio.h,
    server platforms/ps2/src/iop/audsrv.cpp, output audio_out.cpp / audio_live.cpp.
    - **What is served.** audsrv.irx (module name "audsrv", server 0x0870884E) and LIBSD as HLE
      modules in the loadfile table: by file name (`host:audsrv.irx`, `rom0:LIBSD`, `libsd.irx`,
      `freesd.irx`) and, new, by the IRX's own module-info name for LF_F_MOD_BUF_LOAD
      (SifExecModuleBuffer of a bin2c-embedded IRX, how homebrew usually ships audsrv): the
      .iopmod program header -> IRX_ID -> name. LIBSD has no server and drives nothing: the HLE
      audsrv never touches SPU2 registers, so libsd needs no model. Every audsrv function
      number of ps2sdk 3304cd8 answers what the IOP server answers (rpc_server.c/audsrv.c),
      including its quirks: SET_VOLUME accepts 0..100 only while the EE library sends 0..0x3FFF,
      so `audsrv_set_volume(MAX_VOLUME)` returns AUDSRV_ERR_ARGS and leaves the volume at 100;
      SET_FORMAT drops what is queued and re-primes the ring.
    - **Skipped, answered cleanly, logged once.** ADPCM voices (INIT 0; LOAD/PLAY/SET_VOL/FREE
      -AUDSRV_ERR_FORMAT_NOT_SUPPORTED; IS_PLAYING 0): no target or buildable sample needs them
      (ps2sdk's playadpcm also never exits). CDDA (no disc: PLAY/NUMTRACKS/OFFSET/SECTORS/TYPE
      -AUDSRV_ERR_NO_DISC, the rest 0). The samples playadpcm, playcdda, testcd are not built.
    - **Rate and conversion.** Output is 48000 Hz s16 stereo, the SPU2 rate audsrv converts to.
      The consumer runs once per period of 512 frames (audsrv's SPU2 block), period k at EE cycle
      k x 3145728 (exactly 512/48000 s), from audsrv_init to audsrv_quit. Conversion is a
      sample-and-hold with an exact rational phase (output frame i holds input frame
      floor((phase + i x freq) / 48000)): the same zero-order hold as audsrv's lookup tables but
      without their rounded per-block steps, so 22050 Hz consumes exactly 22050 frames per second.
      Accepted formats are exactly audsrv's upsampler table; 8-bit is unsigned ((u-128) << 8,
      the WAV convention; audsrv's own 8-bit expression, b + (b << 8) - 32768 on a signed char,
      is not reproduced); mono goes to both
      channels; volume scales linearly, s x vol / 100. Ring size and prefill are audsrv's (10
      feeds, 5 feeds of silence queued after set_format), so available/queued/wait answers match.
    - **Underrun** = a period, while playing (between the first play_audio and stop/quit), in
      which the ring holds fewer input frames than the period reads (the hold position of its
      last frame + 1). What is there plays, the rest is silence, the counter goes up by one.
      Stopped periods are silence and never underruns. Reported on stderr at exit ("recomp:
      audio: N periods ..., underruns U") and in state-hash item 8 `AUD1` (periods, underruns,
      SHA-256 of all output so far), so `verify --determinism` and the samples runner see both.
    - **Blocking and callbacks on the virtual clock.** audsrv_wait_audio without enough space
      returns kReplyDeferred from the server; the SIF layer keeps the CALL and sends its end
      packet when a later period frees the space (rpc_complete), as the IOP thread's WaitSema
      does. The fill-buffer callback is a real IOP -> EE RPC: at INIT the IOP binds the EE's own
      server 0x0870884E (BIND packet into the EE command buffer; sd = NULL -> bind again next
      period, like rpc_client.c's retry loop), then after a period with enough free space it
      sends a CALL (function 1, rmode 1) and sends no other until the EE's RPC_END comes back.
      The periods are in Ctx::next_event while audsrv runs, and in events_next_wake only while a
      wait is blocked or a callback is armed, so a guest that sleeps forever is still reported as
      a deadlock; skipped periods are caught up at the next sync and before every audsrv RPC.
    - **What the WAV holds.** `--audio-wav <file>` (all platforms) gets every period from the first
      one that plays until quit/exit, 44-byte header patched at exit. Starting at the first played
      period (not at init) keeps the dump independent of when the guest initialized audsrv. The
      bytes are a pure function of the guest and the virtual clock; measured identical across runs
      and between interpreter and translated code for audtone, playwav and playwav2.
    - **Live output: Windows waveOut**, not WASAPI: winmm.dll from System32 loaded at run time (no
      import library, nothing to ship), 8 buffers of 2048 frames; when all are queued the run
      waits for the device, which paces an audio-playing run to real time (~0.34 s ahead at most);
      a device that returns nothing for 2 s, or fails to open, ends live output for the run.
      Only without --deterministic/--hash-out/--dump-frames. The Linux binary is headless (no live
      output). Cross-compiled with -Werror in win-release; NOT run on Windows yet (the Linux box has
      none, #52).
    - **Tests.** Own program tests/elf/ee/audtone.c (rom0:LIBSD + embedded audsrv.irx via bin2c and
      SifExecModuleBuffer; 32 s at 48000 Hz stereo + 32 s at 22050 Hz mono in 2048-byte
      wait_audio/play_audio chunks) and ps2sdk's playwav / playwav2 (unmodified; playwav2 uses the
      fill-buffer callback) with a generated host:song_22k.wav (tests/elf/audio/gen_song_22k.py,
      our own work). ctest e2e_audio (tests/e2e/audio.cmake): both modes, 2 runs each, every dump
      RMS > 0.05, one sha256 across runs and modes, "underruns 0", audtone >= 60 s; the 64 s of
      audtone run inside `make check` because a waiting guest idles cheaply. The samples gate
      covers them in interp mode too (FLOOR 13 -> 16). Spec key `audio = wav` (src/verify).
    - **Licences.** ps2sdk's audsrv (EE libaudsrv and the IOP audsrv.irx) is LGPL-2.0 per its
      file headers, as are the playwav samples; they are statically linked into / embedded in
      guest test ELFs only, whose sources and build (`make elf`) are in the repo and the ps2dev
      image, never into recomp or its outputs (LICENSES.md).
58. **Memory card: mcman's file system on a host folder per port, MCSERV / XMCSERV as an HLE RPC
    server, the mc0: device behind fileio (M4.3).** Model ps2/iop/memcard.h (memcard.cpp), server
    platforms/ps2/src/iop/mcserv.cpp, read from ps2sdk 3304cd8's libmc, mcserv and mcman (LICENSES.md).
    - **Modules.** rom0:MCMAN / XMCMAN and ps2sdk's mcman*.irx (module "mcman_cex") are an HLE
      module that provides the `mc` ioman device; rom0:MCSERV and mcserv-1300/-old.irx register
      server 0x80000400 with the old protocol (0x70..0x80), rom0:XMCSERV and mcserv.irx (-1400,
      -2000; an embedded "mcserv" IRX) with the XMCSERV one (both numberings). These loads failed
      with KE_NOFILE until now (#30's loadfile table); they now get the real server.
    - **Protocol detection exactly as libmc does it.** rpc_stat {result, mcserv_version 0x208,
      mcman_version 0x20B} lives on between calls and a function the module does not serve leaves
      it untouched (mcserv.c), so mcInit's FLUSH(-1) under both numberings followed by INIT 0xFE
      sees -5 on an old server and falls back. INIT answers 0; replies are the 4 or 12 bytes libmc
      asks for. libmc's asynchrony needs nothing special: every call is answered at once, and its
      end packet (with the DMAed data written before it) is what mcSync(MC_WAIT/MC_NOWAIT) polls
      through sceSifCheckStatRpc, as for every other RPC. Reads and getinfo write their data
      straight into EE memory and report size1 = size2 = 0 in mcEndParam(2)_t (as the fileio read
      does, #22).
    - **The card is a folder.** `--mc-dir <dir>` (runtime option; default `<exe dir>/memcard`, so a
      zip-and-run game saves beside itself; never the working directory). Port 0 = `<dir>/mc0/`,
      created at the guest's first card access (nothing is created before). Port 1 = `<dir>/mc1/`
      and holds a card only while that folder exists: an absent second card is the common case,
      and inserting one is creating a folder, so no extra option. No multitap (slot != 0 empty).
      An empty port answers -11 (mcman's PS1 probe after its retries); the first probe of a card
      answers -1 (formatted) / -2 (unformatted), later ones 0; every operation probes first, as
      mcman's do (an operation on an unprobed card answers -1 and does nothing; the ioman device
      absorbs that -1 like mcman's mc_open).
    - **Format state.** A folder is a formatted card. mcFormat / mcUnformat empty the folder
      (only below `<dir>/mc<P>/`; links are removed, never followed); unformatted lasts for the run
      (operations answer -2, free 0), since a folder cannot hold an unformatted card.
    - **Names.** '/' paths from the root, otherwise from the port's current directory (mcChdir,
      shared with the ioman device); "." / ".." lexical, ".." of the root = root. Components of
      1..31 bytes that pass fileio's portable-name rule (#22); anything else is -4 (mcman would
      store 32 bytes unterminated). Lookups are byte-exact (mcman's strncmp) via directory listings,
      so Linux and Windows agree; creating or renaming to a name that differs from an existing one
      only in ASCII case is -5, because Windows could not keep both. Links / reparse points and
      host names the card cannot hold are invisible.
    - **Listings and attributes.** Sorted by name bytes (a folder has no creation order);
      non-root directories list "." and ".." first, the root does not (mcman's getdir skips them);
      the mc0: dread lists them everywhere (mcman's dread2). Modes as mcman writes them:
      directories 0x8427, a new file 0x8417 until closed after a write, then 0x8497, which every
      host file reports. Every created/modified time is the RTC, i.e. the fixed instant of #26
      (2000-01-01 00:00:00), the same clock sceCdReadClock reads; nothing reads a host clock.
      mcSetFileInfo's modes, attr and times last for the run only (no portable place in a folder;
      revisit if a target needs them across runs); its rename (flag 0x10) is real (31 bytes kept).
    - **Space.** 8 MB card: 8001 allocatable 1 KiB clusters (mcman's format: clusters_per_card /
      1000 * 1000 + 1). Used = per directory ceil((2 + entries) / 2), root included, plus
      ceil(size / 1024) per file, computed from the folder each time (stable, and a file dropped
      in from outside counts); free = 8001 - used, so an empty card reports 8000 (the familiar
      "8000 KB free"). A write beyond the free space writes what fits, answers -3 and closes the
      handle (mcman's write path); creating an entry that needs a cluster when none is free is -3.
    - **Handles and errors.** 3 handles over both ports (MAX_FDHANDLES), else -7; mcman's checks
      in its order: -5 for a bad / closed fd, a missing R/W permission or a second writer, -4 for
      missing paths and mkdir of an existing name, -6 for deleting a non-empty directory. Deleting
      or renaming something open is -5 (mcman would allow it; Windows cannot). O_CREAT on an
      existing file empties it (mcman frees the entry and makes a new one). Raw page/block access
      (0x7D-0x7F) answers -5 and CHECK_BLOCK 0 (a folder has no pages), logged once; McDelete's
      undelete flag is -4. The ioman device maps results with mcman_ioerrcode (-4 ENOENT, -5
      EACCES, -6 EEXIST, -7 EMFILE, -3 ENOSPC, -2 EFORMAT, else ENXIO) and uses the old ioman's
      SCE_STM mode bits; without a loaded mcman, mc0: stays -ENODEV.
    - **Determinism / state hash.** Item 9 `MC01` of ps2/state_hash.h: per port a state (untouched
      / empty / unformatted / formatted) and the SHA-256 of the card tree (paths, kinds, modes,
      attrs, times, sizes, bytes) as it is at the record, recomputed only after a guest change.
      A card the guest never touched hashes as zeros, so a folder's content cannot change a run
      that ignores it, while a run that reads a card is a function of its content (like host:).
      Every state hash changes once (a new item). Tests never write into the repo or `~`: the
      samples runner gives every determinism run `--mc-dir runN/memcard` and the profile loop
      every round `<out>/profile/round<r>.memcard` (both fresh) unless the caller names one.
    - **Tests.** Own tests/elf/ee/mctest.c (libmc; built as mctest for XMCSERV and, with
      -DMC_OLD_PROTOCOL, as mctestold for MCSERV; samples.mk learned SAMPLES_OWN_SRC/CFLAGS) and
      ps2sdk's rpc/memorycard mc_example (unmodified; host:ps2dev.icn is our placeholder bytes).
      ctest e2e_memcard_{interp,translated} (tests/e2e/memcard.cmake): fresh-card runs ==
      .expected and deterministic, then two runs of mctest on one folder (run 2 reads run 1's save
      back byte-exact, mctest_run2.expected) and the folder checked on the host side (exact tree,
      sha256 of save.dat and icon.sys derived independently). Unit tests tests/unit/memcard_test.cpp.
      samples FLOOR 16 -> 19.
59. **M4.2 live audio accepted by ear (2026-10-20).** On the Windows PC, in
    a desktop session, out/m42-audio-check.zip's test 2 was played (audtone.exe without
    --deterministic: ~64 s of the 220 -> 880 Hz sweep through waveOut, stereo then mono) and approved
    by ear: "Audio sounds good from recomp". This closes M4.2's live-output item; the deterministic part
    (WAV sha256 == Linux, 0 underruns) had already passed there.
60. **Doom target: two builds of one layer, a virtual clock, a per-frame CRC, fetched inputs (M4.4,
    2026-10-20).** Implements #56. Files: tests/elf/doom/ (GPL-2), tests/elf/doom.mk,
    tools/doom-fetch.sh, tools/doom-native.sh; baseline docs/doom-baseline.md.
    - **Inputs are fetched, pinned, never committed.** `tools/doom-fetch.sh` puts the doomgeneric
      archive (sha256 26f8f60d..., recorded at the first fetch) and freedoom-0.13.0.zip (upstream
      CHECKSUM's 3f9b264f...) into `cache/doom/dl/` (cache/ is ignored), unpacks freedoom2.wad
      (a8772e08...) with COPYING.txt/CREDITS.txt into `cache/doom/host/` (the `--host-dir`), and
      fails on any mismatch, including a stale cached file. `--pgp` also verifies the signed
      CHECKSUM with key 90BB5F79...3DAD from keys.openpgp.org (it verifies; the key is the release
      publisher's, not certified by anyone we trust, and the pinned sha256 stays the gate).
      `make check` reads none of it.
    - **How `make elf` gets the engine.** doom.mk copies the archive from `cache/doom/dl/` when the
      fetch script has run and otherwise wgets it itself, as gskit.mk does; the sha256 check applies
      to both. No WAD is needed to build. The engine objects are doomgeneric's own Makefile list
      minus the X11 backend (doom/engine.list, shared with the native build), compiled unmodified
      from inside the source directory with bare names (Z_ChangeTag records `__FILE__`) at a fixed
      scratch path, with ps2sdk's sample flags (-D_EE -G0 -O2 -Wall, the ps2sdk linkfile) and no
      debug info, so the committed ELFs are reproducible byte for byte; manifest
      tests/elf/bin/doom/SHA256SUMS. Sound stays off (doomgeneric leaves FEATURE_SOUND undefined).
    - **Two builds of one layer.** doom.elf: real clock (GetTimerSystemTime in ms), usleep, gsKit
      present + vsync, libpad on port 0 (rom0:SIO2MAN/PADMAN) mapped to Doom keys, attract mode then
      play. doomdemo.elf (-DDG_DEMO) and the native reference (same layer header dg_common.h):
      no input, a virtual clock, `-timedemo demo1`, and the DG lines. Both: 320x200 framebuffer
      (doomgeneric's scale 1; a quarter of the default 640x400's conversion and upload work),
      uploaded as a CT32 texture each frame and stretched to 640x448; IWAD `host:/freedoom2.wad`
      (with the '/', d_iwad.c's base-name match finds "freedoom2.wad"; `host:freedoom2.wad` would
      be "Unknown or invalid IWAD"); `-nogui` (I_Error would otherwise call system(zenity)).
    - **Virtual clock.** DG_GetTicksMs = 1 + sum of DG_SleepMs arguments + floor(frames x 1000 /
      35): a pure function of the calls, identical on both builds; it starts at 1 because i_timer.c
      takes a first reading of 0 as "no base time". The real clock would make the number of wipe
      frames (D_Display polls I_GetTime) depend on speed.
    - **-timedemo, not -playdemo.** timedemo sets singletics: one tic per drawn frame, no clock in
      TryRunTics, so frame n is a fixed point of the game. Its end is `I_Error("timed ...")`, which
      exits -1 after printing realtics/fps; an I_AtExit(run_on_error) handler registered in DG_Init
      (so it runs after every engine handler) sees timingdemo cleared with frames drawn, prints
      DGEND (frames, gametic, map, gamestate, leveltime, kills/items/secrets, health) and exits 0.
      Any other I_Error prints DGERROR and keeps exit -1. I_Quit (menu quit in doom.elf) does not
      exit in doomgeneric (no ORIGCODE), so a run_on_error=false handler exits 0 there. -playdemo
      ends through I_Quit too, but ties frames to the clock. -statdump is compiled out (ORIGCODE).
    - **What the hash covers.** Per DG_DrawFrame: `DGFRAME <n> gametic <g> crc <CRC-32 (zlib) of
      the 320x200 32-bit DG_ScreenBuffer as stored, 0x00RRGGBB little-endian>`, i.e. every drawn
      pixel after the palette (gamma, damage/pickup tints), not the 8-bit screen. Only lines starting
      with DG are compared; the engine's own output (paths, zone address, realtics/fps) is not.
    - **Uninitialised memory, measured.** Two native runs differed in 31 frames: the first wipe
      (frames 0-27, ~80 pixels) captures I_VideoBuffer before anything was drawn into it, i.e. stale
      zone memory that holds heap pointers; frames 1256, 1807, 2111 differ in 1-2 pixels each (the
      renderer reads a byte or two of memory that holds addresses). The demo layer zeroes
      I_VideoBuffer once, at the first clock reading after I_InitGraphics allocated it (before any
      drawing; as if it were calloc'd), which removes the first group without touching the engine.
      The other three stay: the native reference runs with ASLR off (`setarch -R`, which needs
      `docker run --security-opt seccomp=unconfined`: Docker's default profile refuses that
      personality, and `docker compose run` cannot relax it), where 2 runs are byte-identical, and
      4 runs with ASLR on list the address-dependent frames in tests/elf/doom/doomdemo.addrdep
      (1256, 1807, 2111). The PS2 build has other addresses (32-bit, other heap), so M4.5 must
      expect those frames (and possibly others whose stale bytes are stable natively) to differ
      from the native CRC; doomdemo.expected is the exact no-ASLR output.
    - **Legal scan.** The Doom ELFs link libcglue (`rom:ROMVER`) and doom.elf names rom0:SIO2MAN /
      rom0:PADMAN: tools/legal-scan.sh check 2 excludes tests/elf/bin/doom/*.elf and check 5 accepts
      ELFs named in tests/elf/bin/doom/SHA256SUMS, as for samples (#19) and gsKit (#27).
61. **One clock in both modes: MMIO at the instruction's cycle, a block guard for events, ZRET at
    COMP (M4.5 part a, 2026-10-20). Runtime ABI 8.** doom.elf (real clock) printed the same in both
    modes but its 1200-field state hashes differed (`c972ec55...` vs `0e625c6d...`, cycles_total
    +251). Measured with a temporary per-syscall / per-timer-read log: the guest made the same
    212683 syscalls and 71779 timer reads in both modes, but T2_COUNT reads differed by one tick now
    and then, so polling loops ran a different number of iterations, and at field 1200 the
    translated guest was 3 cycles off the interpreter's stop point. Three causes, all fixed:
    - **MMIO saw the block's start cycle** (#20 allowed it; timer.h said so). Translated code adds
      its block's cycles only at the block's exits, so a device read or write mid-block (src/emit/
      emit.cpp, every rt::mem_* call; BC0x's ps2::dmac::cpcond0) happened up to a block early. Now
      every rt::mem_* helper takes a trailing `pending` = the block's cycles up to and including the
      instruction (as ops::cop0_mfc0 already did, #16) and the MMIO slow path runs under
      rt::MmioClock (recomp/mem.h): ctx->cycles + pending for the access, restored after. The RAM
      fast path never looks at it; the interpreter passes 0. cpcond0(ctx, pending) likewise. This
      alone took doom.elf's gap from 251 to 28 cycles and made every timer value equal.
    - **Events at back-edges only** (#20's "interrupt position differs"). The remaining 28 cycles
      were the --frames stop (the interpreter stops at the first unit at/after the VBLANK, translated
      code at its next back-edge or dispatcher return), and 133 of 20648 interrupts were taken at
      other instructions. Now every block starts with `RECOMP_BLOCK_GUARD(ctx, n, start)`
      (recomp/gen_support.h): n = the block's cycles on its longest path; if ctx->cycles + n >
      ctx->next_event, an event falls due inside it, and the block goes to the dispatcher (event
      already due: serviced first) and then to the interpreter (RECOMP_REQUEST_INTERP), which checks
      the clock between units exactly as a --no-translate run and returns at the next table entry.
      Since writes can lower next_event mid-block (device writes, EI, MTC0 Status), the post-store
      check becomes `if (ctx->exited || ctx->cycles + cyc_after >= ctx->next_event)` and also follows
      EI and MTC0: the dispatcher services the event before the next unit, as the interpreter does.
      RECOMP_POLL at back-edges stays. Cost: one compare per block, one interpreted block per event;
      the profile loop gains entries at the instruction after EI (doom 2 -> 4 rounds, fixed point);
      doom.elf 99.994% translated cycles, doomdemo 99.998%; doomdemo 6000 fields translated 91 s
      (81 s at M4.4, measured beside an interpreter run).
    - **Timer model: ZRET synced while the counter shows COMP** (found by the new test, a bug in both
      modes since M2.2). counter_advance treated count == COMP as "a full period to go" and counted
      it on to COMP + 1, so a handler that cleared EQUF right after the match (count still COMP) sent
      the counter up to FFFF and round: a 65536-tick period instead of COMP + 1. Now the next tick
      from COMP is 0 (an overflow when COMP = FFFF), as #20 states; pinned in tests/unit/timer_test.cpp.
    - **Regression test.** Own program tests/elf/ee/clockmodes.c (samples.mk; .expected DERIVED FROM
      THE TIMER/COP0 SEMANTICS, NOT HARDWARE: a T0 read between two Count reads in one block must lie
      in their window, 16 TIMER1 interrupts, done) and tests/e2e/clock_modes.cmake (e2e_clock_modes):
      one translated build, stdout == expected in both modes, hash.json identical apart from "mode".
      On the M4.4 code the translated run prints "inside their Count window 0/32" (interp 32/32) and
      its final state differs. samples FLOOR 19 -> 20 (clockmodes passes the interp gate).
    - **Consequences.** #20's "interrupt position differs between modes" and the state_hash.h rule
      "only stdout is compared across modes" no longer hold: both modes of one build now write the
      same hash.json (doom.elf 1200 fields, doomdemo 5417, clockmodes). ABI 8 (abi.h): the mem
      helpers' and cpcond0's extra argument and RECOMP_BLOCK_GUARD; Ctx unchanged. The golden TU
      gains one guard per block and the new store checks; doom.elf's interp hashes, the gsKit golden
      frame hashes and doomdemo's final state (`ce56892e...`) are unchanged.
62. **Doom checksum policy: exact against the PS2 reference (Play!), exact against native outside a
    committed frame list; the Doom gate (M4.5, 2026-10-20).** Number provisional: parallel M4.5
    work may take #61. Files: tools/doom-gate.sh + tools/doom-gate.py, tests/elf/doom/
    doomdemo.ps2.expected, doomdemo.frames.tsv, doom-menu.pad, tests/golden/doom/doom-smoke.tsv;
    results docs/doom-gate.md. PLAN M4.5's "checksum == native (else SSIM >= 0.97 vs Play!)".
    - **Evidence.** Play! (recomp-oracle, pinned commit, docs/oracle.md, no new patch) runs
      doomdemo.elf on the same `host:` WAD to DGEND in 107 s and prints DG lines **identical to
      recomp's** in both modes: all 2702 CRCs, every gametic, DGEND. Play! times the run differently
      (254 frames by field 600 vs recomp's 293), so the CRCs do not depend on emulator timing. The
      25 frames that differ from native are therefore a property of the PS2 build (32-bit heap and
      stack layout), not of recomp. Pixel level: recomp's field dumps, turned back into the
      320x200 buffer (nearest-scaled sprite; every one CRC-checked against recomp's DGFRAME line),
      vs native dumps (new DG_DUMP_* option of doomgeneric_headless.c; open/write only, the
      dumping run's DG lines == doomdemo.expected): 20 frames differ in 1 pixel, 2 in 2, one in 4
      (1256), one in 5 (161), one in 11 (2503, one row); luma SSIM >= 0.998895, RGB >= 0.998646.
      Native under ASLR: 30 more runs, each differs from the ASLR-off reference in exactly 1256,
      1807 and 2111 and nowhere else.
    - **Two classes, recorded per frame in doomdemo.frames.tsv** (rule: a frame
      that varies between native runs decides nothing). `native-unstable` (1256 1807 2111,
      = doomdemo.addrdep): no native CRC comparison, state (gametic) only, no pixel figure. `ps2-layout`
      (the other 22, stable on native): native CRC and PS2 CRC recorded, pixel count / SSIM / bbox
      recorded as evidence only. Neither class has a tolerance.
    - **Gate rules** (tools/doom-gate.py docstring P0-P6): P1 every recomp run == doomdemo.ps2.expected
      exactly (all lines); P2 DGEND and every gametic == native, every CRC == native outside the list;
      P3 the committed files agree (the PS2 and native references differ exactly in the listed CRCs,
      every addrdep frame is native-unstable); P4 Play! re-run (cached by ELF/WAD/run.sh/patches/
      image) == doomdemo.ps2.expected; P5 interp == translated (stdout, final state hash), coverage
      >= 99 %; P0 the native reference rebuilt and re-run == doomdemo.expected, and any frame that
      varies in this run's ASLR runs must already be a native-unstable row; P6 doom.elf smoke (exit
      0 at 600 fields, Start at field 300 opens the main menu: field 400 == golden picture checked
      by eye, interp == translated stdout and pictures). SSIM >= 0.97 is not needed: the PS2
      comparison is exact, which is stronger than PLAN's fallback.
    - **doom.elf state hash across modes is not gated yet** (`--strict-state` turns it on). doom.elf
      reads the EE timer, and translated code accounts 152 cycles differently over 600 fields
      (2625968230 vs 2625968382), being fixed in M4.5a; turn the switch on (DOOM_STRICT_STATE=1 or
      the flag) when that lands, and re-check the menu golden then.
    - **Windows == Linux** is checked by out/doom-win/check.ps1 (tools/doom-gate.py winpkg): the
      x86_64-windows translated builds from the gate's own --out, the WAD with Freedoom's COPYING /
      CREDITS (BSD-3, agreed), and the Linux results of the same build: DG lines
      (translated and --no-translate), hash.json byte-equal (translated), doom.exe stdout + hash.json.
63. **The M4 gate: one command on a clean checkout, Windows results as a committed record with
    staleness (M4.6, 2026-10-20).** Files: tools/m4-gate.sh + tools/m4-gate.py, docs/m4-windows.tsv;
    results docs/m4-results.md and runs/m4-gate/summary.{md,tsv}.
    - **What it runs.** `make check` (or `--check-log` of an earlier m4-gate run whose commit and both
      recomp sha256s, linux-release and linux-check, equal this build's; the M4 ctest tests are then
      re-run with `ctest -R`), facts from the M4 tests' own artifacts (samples runner samples.json,
      hash.json, --audio-wav dumps through tools/wav-stats.py, the card folders), a memory card
      persistence re-run of the built mctest in both modes, tools/doom-gate.sh in its default
      strict mode (or `--reuse-doom` of a summary naming this commit and recomp), tools/legal-scan.sh.
      Nothing is re-implemented: every Linux row is a test's own pass condition plus the numbers it
      measured, so the gate cannot pass where `make check` / the Doom gate would fail.
    - **What counts as passing.** Every Linux row PASS (doom-gate INFO rows decide nothing), every
      row's provenance equal (one recomp build, one commit: #51 B1), and a clean checkout that is
      still clean and at the same HEAD at the end (`git status --porcelain --ignore-submodules=dirty`
      empty). `--allow-dirty` runs everything but is never a pass: row 0 says NOT GATING and the
      verdict is M4_GATE_FAIL. M4_LINUX_OK / M4_LINUX_FAIL is printed before the verdict either way.
    - **Windows is a record, not a run.** There is no Windows here (#52). docs/m4-windows.tsv holds
      one row per Windows result (check, package, package sha256, commit, dirty, result, date, who,
      note); the last row per check counts. A row is OK only if its result is exactly the check's
      token (M41_WIN_OK, M42_WIN_OK, M43_WIN_OK, DOOM_WIN_OK; APPROVED for audio-live), its commit is
      an ancestor of HEAD, nothing in the check's scope changed since that commit (scope = src,
      runtime, platforms, cmake, CMakeLists.txt, CMakePresets.json, third_party,
      docker/build.Dockerfile, plus the check's guest ELF and expected files), and the package was
      built from a clean tree. Otherwise it is STALE (with the commits and the runtime ABI change
      that make it so), PENDING or FAIL, and M4_GATE_OK needs every check OK. The rows from before
      this gate are recorded as they were reported: their packages carry no dirty flag ("unknown"),
      the audio and memcard commits are inferred from the zip times, so they are STALE in any case;
      the ABI 7 -> 8 change of 3069d9c is named in their rows.
    - **audio-live is the one exception:** The by-ear approval (#59) is a human judgement that
      nobody should be asked to repeat for unrelated changes; it carries while its own scope
      (audio_live.cpp, audio_out.cpp, ps2/iop/audio.h, audtone.elf) is unchanged, whatever the dirty
      flag. The automated live run (exit 0, stdout, 55-90 s wall) is part of the `audio` check and
      is re-run with every package.
    - **One round trip.** `--windows-packages` builds every package from the checkout under test:
      pad / audio / memcard (x86_64-linux and x86_64-windows translated builds into one --out, the
      Linux binary run exactly as check.ps1 runs the Windows one, so stdout, hash.json, WAV and card
      file hashes are compared with the same build) and the Doom gate's own package, each zip with
      README.txt naming the commit, dirty state and recomp sha256; out/m4-win/m4-win.zip holds the
      four zips, manifest.tsv and check-all.ps1, which verifies each zip's sha256, runs its check
      and prints the RECORD lines to append to docs/m4-windows.tsv.

## 2026-10-20 — M4.6d review-fix batch 1 (IOP HLE servers; docs/m4-review.md B1, S3-S7, N4, N10, N11)

64. **audsrv: SET_VOLUME in SPU2 units, the audio content checked, what #57 claimed corrected (amends
    #57; review B1, S7, N4, N11).** Checked against ps2sdk 3304cd8 (iop/sound/audsrv/src, ee/rpc/audsrv).
    - **Volume (B1).** #57's "SET_VOLUME accepts 0..100 only, a quirk" was wrong: audsrv.c includes
      its own spu.h, whose `MAX_VOLUME` is 0x3FFF (the 100 is the EE header's scale), and
      audsrv_set_volume accepts 0..0x3FFF, else AUDSRV_ERR_ARGS (audsrv.c:393-404). The EE library
      sends `vol_values[volume / 4]` (audsrv_rpc.c:183-194): 100 -> 0x3FFF, 50 -> 0x0BC2. The IOP
      writes the value to core 1's BVOL (the sound-data input volume, 0 while stopped) with core 1's
      master volume at 0x3FFF (update_volume). Now: accepted 0..0x3FFF, default 0x3FFF, output
      `s * vol / 0x3FFF`, i.e. 0x3FFF is taken as unity (what the HLE always played, so the first
      64 s of audtone's dump are unchanged). The absolute gain of BVOL 0x3FFF on real SPU2 output is
      not modelled (no hardware here; a level choice, not a protocol answer). audtone.expected:
      `set_volume 5` -> `set_volume 0` (audsrv_set_volume(MAX_VOLUME) sends 0x3FFF, accepted), and
      audtone now plays a third segment, 4 s of 48000 Hz stereo after audsrv_set_volume(50)
      (`set_volume(50) 0`, `set_format 48000 Hz 16-bit stereo: 0`, `played 768000 bytes in 375
      chunks of 2048 (4 s), 0 short writes` = 4 x 48000 frames / 512 per chunk). Its .run guard goes
      4200 -> 4500 fields (68 s of guest time). Unit tests: SET_VOLUME 0x4000 / -1 -> 5, 0x0BC2 and
      0x3FFF -> 0; the stream scales 30000 to 5511 at 0x0BC2.
    - **Content checks (N4).** New tools/wav-check.py, run by e2e_audio on the dump (all four dumps of
      a program have one sha256 already): playwav / playwav2 must be exactly the zero-order-hold
      upsample to 48000 Hz of song_22k.wav from byte 0x30 on (both fseek there and stream the rest
      as 22050 Hz 16-bit stereo) for some start frame and phase, with 0 mismatching frames, and
      audsrv_quit may drop at most one ring (9400 bytes = 2350 frames); audtone's last segment must
      be its first 4 s scaled by 0x0BC2 / 0x3FFF, every sample within 1 LSB, RMS ratio within 0.2 %.
      Negative-tested by hand: one flipped bit in a playwav dump, and a tighter --max-lost, fail.
    - **Fixed (S7, cheap and visible to games).** (a) Prefill split: audsrv_set_format sets
      writepos 0, readpos (5 * feed) & ~3, so *available* is (5 * feed) & ~3 and queued the rest;
      #57 had them the other way round (differs where 5 * feed is not a multiple of 4: 22050/16/1
      2348 available / 2352 queued, 11025/8/1 584 / 586). (b) A fill-buffer callback that comes due
      while the previous one is in flight is no longer dropped: rpc_client.c's play thread waits on
      rpc_sema and then always sends, so it is sent when the previous call's end arrives.
      (c) CDDA without a disc as cdrom.c answers it: initialize_cdda fails (disc type
      -AUDSRV_ERR_NO_DISC is not CDDA -> -AUDSRV_ERR_ARGS), so PLAY_CD / PLAY_SECTORS answer
      +AUDSRV_ERR_NOT_INITIALIZED (1), GET_NUMTRACKS / GET_TRACKOFFSET -AUDSRV_ERR_ARGS (-5),
      GET_CD_TYPE -AUDSRV_ERR_NO_DISC (-6); #57 answered -6 for all five.
    - **#57's "available/queued/wait answers match" is withdrawn.** It is: the same RPC surface and
      the same answers for a stream that neither underruns nor fills the ring exactly, with a cleaner
      ring model. Known deviations, kept by design: the IOP's upsamplers advance a fixed whole step
      per 512-frame block (44100 Hz 470 frames instead of 470.4, 22050 Hz 235 instead of 235.2), so
      the IOP drains 0.08-0.5 % slower than the exact rate recomp uses (a producer paced at exactly
      the nominal rate slowly fills the ring on hardware; wait_audio-paced programs, every target so
      far, see no difference); the IOP's available() / queued() answer 0 both for an empty and for an
      exactly full ring (writepos == readpos) and on underrun its read head runs past the write
      head into stale bytes, where recomp plays silence and counts an underrun; the prefill plays
      what the ring held (zeros only the first time), recomp plays zeros; while a callback is in
      flight the IOP play thread stops rendering until its end, recomp keeps rendering; audsrv_quit
      does not clear `initialized` on the IOP (a second audsrv_init answers 0 and starts no play
      thread), recomp re-initializes; set_volume applies to what is already queued on both, but on
      the IOP from the next SPU2 block, here from the next period; the 8-bit conversion (#57).
65. **Memory card: mcman's directory slots, a full-card write that keeps the size, unformat probes
    -2 again, and the .expected lines re-derived from mcman (amends #58; review S3, S4, N10).**
    Checked against ps2sdk 3304cd8 iop/memorycard/mcman (main.c, ps2mc_fio.c, mcsio2.c), mcserv
    and ee/rpc/memorycard/src/libmc.c.
    - **Unformat (S3a).** McUnformat sets cardform = 0 (main.c:1079). The next McDetectCard2 /
      McDetectCard -> mcman_probePS2Card finds McGetFormat() == 0, re-reads the card
      (mcman_setdevinfos: the superblock is gone -> cardform -1, sceMcResNoFormat) and answers -2;
      McDetectCard2 still sets cardtype PS2 for any r >= -9; later probes see cardform -1 != 0 and
      answer 0. memcard.cpp's unformat() now clears `seen`, so the next probe answers -2 once.
    - **Directory slots (S3b).** mcman never shrinks a directory: mcman_delete2 ->
      McSetDirEntryState clears the entry's EXISTS bit and frees its cluster chain, the parent's
      length stays; mcman_open2 puts a new entry in the first slot without EXISTS (getdirinfo's
      maxent) and appends one (a new directory cluster when length % 2 == 0) only when there is
      none; O_CREAT on an existing file frees its slot first and then takes the first free one;
      mcman_getentspace answers (length & 1) + the slots without EXISTS; mcman_getdir2 and
      mcman_dread2 walk the slots in order and skip the free ones. The HLE now keeps, per directory
      the guest changed in this run, the slot order with freed slots (taken from the folder,
      sorted, at the first change; entries appearing / vanishing in the folder from outside are
      appended / freed); free clusters count a directory as ceil((2 + slots) / 2) with freed slots,
      listings (getdir and the mc0: dread) come in slot order. A directory the run did not change is
      its folder: sorted by name, no free slots, and so is every directory in the next run (a folder
      keeps no deleted entries): the one deviation left here (mctest_run2 line 3-4, below).
    - **Full card (S4).** mcman_write2: the first write through a handle clears CLOSED (mcman_close2
      with unknown2 = 1), clusters are then allocated and filled until mcman_fatWseek finds none, and
      the write answers -3 before the mcman_close2 that stores the length; McWrite's error clears the
      handle. Now: a write that needs more clusters than the file's chain has plus what is free
      answers -3, writes nothing to the host file (its size stays what it was before the call), the
      file's chain is recorded as holding every free cluster (the card is full; the run's Meta.alloc,
      used by later writes and freed by delete or O_CREAT), CLOSED is off, the handle is closed.
    - **Smaller items (N10) fixed:** wildcards follow mcman_checkdirpath (a name that ends where the
      pattern has '?' matches: "AB??" takes "AB"; '?' right after '*' is swallowed); renaming an entry
      to its own name is -4 (mcman_setinfo2 finds it with getdirinfo); delete no longer checks the W
      bit (mcman_delete2 does only while PS1CardFlag is 0, and it is 1 by default).
    - **#58 corrected:** "Deleting or renaming something open is -5 (mcman would allow it)": mcman
      refuses deleting an open file or directory too (McSetDirEntryState compares every handle's
      cluster/fsindex); only renaming something open is a deviation (mcman_setinfo2 checks no
      handle; refused here because Windows cannot rename an open file).
    - **Left as known deviations (N10):** before any probe an operation under XMCMAN answers -1 here,
      while mcman_detectcard -> probePS2Card2 fails detection (-13 at first, the PS1 probe's answer
      after it; not traced to one value); an operation on an unformatted card that was probed twice
      answers -2 here (XMCMAN's probePS2Card2 answers -2 for cardform -1 too; the old MCMAN's
      full probe answers 0 and mcman would read the erased card); Windows host-name safety (8.3
      short names, non-ASCII case folding, CONIN$/CONOUT$, whether mingw's remove_all follows NTFS
      junctions) is unverified; mctestold (old protocol) runs in interp mode only. mcSetFileInfo
      results, slot order and the chain beyond a full write last for the run only.
    - **The .expected lines (S3: "label them or derive them").** Every line of tests/elf/ee/
      mctest.expected, mctestold.expected and mctest_run2.expected (copied to bin/samples/) that
      depends on these rules was re-derived from mcman, by tracing mctest.c through the functions
      above, not taken from recomp's output; the run then had to agree. Changed lines and why:
      - line 9, after mcUnformat: `mcGetInfo(0): -2, type 2, free 0, format 0` in both protocols.
        XMCSERV _McGetInfo2: McDetectCard2 -> -2 (above), r < -1 -> free 0 and formatted 0, type
        McGetMcType = 2; it returns r. Old MCSERV _McGetInfo: McDetectCard (= McDetectCard2 in the
        non-X MCMAN) -> -2, r < -1 -> free 0; libmc's mcGetInfoApdxOld reports format =
        (type == NONE || result == -2) ? 0 : 1 = 0 (was `0, ... format 1` there, `0, ... format 0`
        for XMCSERV).
      - the /RECOMP-MCTEST listing after the writes: `save.dat`, `icon.sys`, `delete.me` in that
        order (slots 2, 3, 4 in creation order; was name order).
      - the "*" listing after the delete: `save.dat`, `icon.sys` (slot 4 freed).
      - `mcGetEntSpace: 2` (XMCSERV only): /RECOMP-MCTEST has length 5 (".", "..", save.dat, icon.sys,
        delete.me; delete.me's slot kept), 5 & 1 = 1 plus one slot without EXISTS (was 0).
      - the mc0: dread listing: `save.dat`, `icon.sys`, `sub` (sub takes delete.me's freed slot 4:
        maxent = the first free slot, so no directory cluster).
      - the last mcGetInfo: free 7990 (was 7991). Trace (1 KiB clusters, 8001 allocatable, 8000 free
        after mcman_format2: the root's cluster): mkdir /RECOMP-MCTEST appends root entry 2 (length 2
        == maxent, 2 % 2 == 0: a second root cluster) and allocates the directory's cluster ->
        7998; save.dat appends entry 2 (new directory cluster) + 5 data clusters -> 7992; icon.sys
        entry 3 (same cluster) + 1 -> 7991; delete.me entry 4 (new cluster) + 1 -> 7989 (line 23, as
        before); delete delete.me frees its 1 data cluster, not the slot -> 7990; sub takes slot 4
        and one cluster, rmdir sub frees it -> 7990.
      - Unchanged lines were checked against the same trace (7989 at line 23, the -4 / -6 / -5 / -7
        answers, sizes and modes); listing order of a directory the run did not change (none in
        mctest after the format) and the root listing are as before.
      - mctest_run2.expected lines 3-4 stay `free 7991`: the HLE's documented deviation, not mcman.
        Run 2 starts from run 1's folder, which holds RECOMP-MCTEST/{icon.sys, save.dat} and no
        trace of delete.me's slot, so the directory has length 4 (2 clusters): root 2 + 2 + 5 + 1 =
        10 used. On a real card run 1 would leave length 5 (3 clusters) and mcman would answer
        7990. Every later run-2 line follows from the format, like run 1.
      - mc_example.expected is unchanged (an empty card, no delete, no listing after writing).
    - Not done: the review's suggested cross-check of mctest against Play!'s MCSERV HLE (an
      independent second implementation); the .expected files are derivations from the mcman
      source as above, not captured anywhere.
66. **Loadfile: embedded padman / sio2man IRXs by module name and ps2sdk's other file names; padman
    SET_MMODE as padSetMainMode (review S5, S6, N11).**
    - **Module names (S5).** Every build of a ps2sdk IOP module shares its IRX_ID name: sio2man.c
      "sio2man" (the SIO2LOG build "sio2man_logger"), freepad.c "padman" (XPADMAN by default, the
      old-protocol padman-1300 and padman-2000 built from the same source), mcman "mcman_cex",
      mcserv "mcserv". SifExecModuleBuffer of an embedded sio2man / padman now loads the HLE module
      (was KE_ERROR, so no pad server); an embedded "padman" is taken for the default XPADMAN build,
      as #58 already did for "mcserv": libpad binds 0x80000100 or the old 0x8000010F, whichever
      exists, so either EE library works with it. SearchModuleByName also finds a loaded row by these
      module-info names. File names now include the Makefiles' IOP_BIN / IOP_BIN_ALTNAMES:
      mcman-2000.irx; freesio2, rsio2man, sio2man-old/-1300/-1400/-2000/-nano.irx; padman-1300.irx
      and padman-old.irx (the old protocol), padman-1400, padman-2000, rpadman.irx (XPADMAN). Unit
      test iop_hle_test "loadfile - embedded padman / sio2man / mcman / mcserv IRXs".
    - **SET_MMODE (S6).** padMiscFuncs.c padSetMainMode (105-125): 0 when mode >= numModes (or while
      a task is busy / the pad not ready), otherwise mode and lock are stored and TASK_SET_MAIN_MODE
      sends both to the pad (padCmds.c SetMainMode: inbuffer[3] = mode, [4] = lock); nothing there
      makes a locked pad refuse a mode change, the lock locks the pad's own ANALOG button. The HLE
      ignored mode changes while locked and answered 1 for any mode: now any mode < 2 applies, mode
      >= 2 answers 0, the lock is stored as given and reported as is in the pad area
      (ee_pdata.lock), 0 until the first padSetMainMode (padman's zeroed state; was 2). rom0:PADMAN
      cannot be read; the old protocol is answered like ps2sdk's padman-1300, the same source built
      for the old protocol. That is a decision, not a fact about the ROM module. The busy answer is
      not modelled (commands complete within a field here, #54).
    - **N11.** GET_MODVER answers 0x0306 (padGetModVersion returns _irx_id.v of IRX_ID("padman", 3,
      6); was 0x0104). Left: actData stays zero (padman fills it from the pad's actuator query, which
      needs DualShock 2 response bytes nobody here has measured; no target reads it).
67. **M4.6 review outcomes (2026-10-20).**
    - **#59's approval is superseded, not extended.** The by-ear approval (#59) was of audtone
      built with the wrong SET_VOLUME range (B1, #64): its set_volume call was rejected and played at
      full scale. The combined Windows round trip after the review fixes includes a new listen,
      which replaces #59 as the live-audio evidence; until then the audio-live row is STALE.
    - **Pacing and a window are a post-M4 item (ruling, 2026-10-20;
      Q14).** M4's gate stays as written (headless demo playback, boot to the menu).
      Right after M4: a window presenting the GS output, real-time pacing from the VBLANK clock
      (the audio clock while audio plays), focus-aware input. TARGETS #5 and docs/doom-baseline.md no
      longer call doom.elf "playable".
    - **Keyboard capture is a fix, not a question (review S9).** The Windows live
      input reads GetAsyncKeyState whatever window has focus; batch 2 restricts it to when the
      binary's own console/window has focus.
    - **The review (docs/m4-review.md) is committed with batch 1;** S1, S2 (its negative test made
      permanent), N3, N5-N8 go to batch 2.

## 2026-10-20 — M4.6d review-fix batch 2 (emitter clock, gates, licensing; docs/m4-review.md S1, S2, N3, N5-N8)

68. **M4.6d batch 2: events scheduled mid-block, pending without a default, focus-gated keyboard,
    complete Doom gates only, narrower legal exclusions, the GPL text with doom.exe (amends #61,
    #62, #63, #64, #54, #11/#19/#27/#60 and #56; implements #67's keyboard bullet).** One number
    for the batch: code comments cite #68 with the review item.
    - **S1, post-store check against the block span (amends #61).** #61's check after a store / EI /
      MTC0 was `ctx->cycles + cyc_after >= next_event`: true only if the event was already due at
      the store. A device write that schedules an event a few cycles ahead (a DMAC CHCR kick:
      completion at +16 + 2*QWC; timer COMP/MODE) inside the rest of the block was serviced at the
      next guard / back-edge / dispatcher, after the block, while the interpreter takes it at the
      first unit at or after it. Now the check is the block guard's own test,
      `ctx->cycles + span > next_event` (span = the block's cycles on its longest path,
      src/emit/emit.cpp exit_check): the guard admitted `cycles + span <= next_event`, so the test
      is true only after a write moved next_event inside the block, and then the block leaves at
      pc+4 having accounted the store's cycles; an event already due is serviced at once, a later
      one sends the rest of the block to the interpreter (pc+4 is no table entry, or that entry's
      own guard), which services it at the same instruction as --no-translate. No new cost on the
      common path (one compare, as before); no ABI change (generated code only). The golden TU's 65
      exit checks now carry their block's guard value. **Regression test:** clockmodes phase 3
      (tests/elf/ee/clockmodes.c): dma_kick() is one block (Count, the toSPR CHCR store, 256 nops,
      Count); four kicks (QWC 1/4/16/32); the DMAC handler reads Count; the completion must land
      16+2*QWC..160 cycles after the kick. .expected (DERIVED FROM THE MODEL, NOT HARDWARE) gains
      `dma completions inside their kicking block 4/4`. On the old emitter (3447837) e2e_clock_modes
      fails: interp prints 4/4, translated `0/4` (measured with a temporary print: interp 20/26/50/82
      cycles = 2+16+2*QWC, translated 260 for every kick). With the fix both modes print 4/4 and
      hash.json is identical.
    - **N3, no default `pending`.** rt::mem_* (recomp/mem.h) and ps2::dmac::cpcond0 no longer
      default `pending` to 0. cpcond0's two callers (interpreter, dmac_test) pass 0. For the mem
      helpers the pending-less forms (reads (ctx, addr), writes (ctx, addr, value)) remain as
      separate overloads for the interpreter, HLE servers and tests, declared only when
      RECOMP_GENERATED_TU is not defined; every generated TU starts with
      `#define RECOMP_GENERATED_TU 1` before its include, so an emitter call site that drops the
      argument does not compile. tests/unit/gen_tu_test.cpp static_asserts exactly that. Exact
      `pending` values are pinned again where 3069d9c had cut the patterns (cop1/vu0 lwc1/swc1/
      lqc2/sqc2: 1; emit_test: the slot store 2, BC0F 1, lw $zero 235), plus a new case with values
      from the decoder's cycle table: a mid-block store, BC0x and a branch-likely slot store (the
      review found none for the last two). events.h's stale "an interrupt lands at a different
      instruction in the two modes" corrected.
    - **Keyboard only with the focus (#67; amends #54).** pad_live.cpp reads GetAsyncKeyState only
      while keyboard_has_focus(): the foreground window is a window of this process, or the console
      window (GetConsoleWindow, classic conhost), or shares the console window's GA_ROOTOWNER
      (Windows Terminal: ConPTY's pseudo console window is owned by the terminal window, so any tab
      of that Terminal window counts). An unowned pseudo window matches nothing: keyboard off, a
      stderr note. XInput unchanged (a device, not a capture). The rule is a pure function on opaque
      handles, unit-tested on Linux; the Windows calls are cross-built (-Werror) only. **Not
      verified here:** which Terminal versions own the pseudo window, multi-tab behaviour, that
      SetForegroundWindow with the Alt trick works on the Windows PC. The M4.1 check script (m4-gate.py
      PAD_PS1) now focuses the console (or its owner) before the live cases, FAILs if it cannot,
      and adds `live_unfocused`: a form of the script (its own STA runspace) takes the foreground,
      Z is held, the binary must print `btns 0000`.
    - **S2, a reused Doom summary must be a full gate run (amends #62, #63).** doom-gate.py: under
      --no-oracle P4 is an INFO row ("nothing compared"), never PASS (p4_row); the summary's options
      line records `strict-state, oracle, native (re-run / not re-run (--no-native)), build (fresh /
      skipped (--skip-build))`. m4-gate.py doom_rows adds the gating row "Doom gate ran in full":
      options exactly `strict-state on`, `oracle run/cached`, `native re-run`, `build fresh`, and both
      P0 rows and the P4 row present and PASS. Provenance (commit, recomp sha256) was already
      checked. tests/gate/gate_selftest.py (ctest `gate_selftest`, in `make check`) writes summaries
      with doom-gate.py's own writer and checks rejection of --no-oracle, --no-native, both,
      --skip-build, --no-strict-state, the review's hand edit (and each of its edits alone), a
      pre-#68 options line, another commit, another recomp sha256, no summary; a full run is the
      positive control. The review's edited summary run through HEAD's (3447837) m4-gate.py: 0 FAIL
      rows (accepted); through the new one: rejected.
    - **N7, prerequisites first (amends #63).** m4-gate.sh (unless --reuse-doom / --no-doom) and
      doom-gate.sh check cache/doom/host/freedoom2.wad, the pinned doomgeneric archive and the
      recomp-oracle image (doom-gate.sh: unless --no-oracle) before anything else, and fail at once
      naming `tools/doom-fetch.sh` / `make oracle-image`. docs/doom-gate.md says so. "One command on
      a clean checkout" therefore means: after those two once-per-machine commands.
    - **N8, the check-script generators are in the Windows scope (amends #63).** Chosen over a
      check.ps1 sha256 in the record (no record format change, and a generator change is exactly
      what can weaken a check): pad, audio and memcard add tools/m4-gate.py, doom adds
      tools/m4-gate.py and tools/doom-gate.py (WIN_GENERATORS). audio-live keeps #63's own scope (a
      person's judgement of the sound). gate_selftest checks the scopes.
    - **audtone is 68 s now (#64).** m4-gate's audio package runs `--frames 4500` (= audtone.run's
      guard; 4076 fields of audio, the program exits by itself), the prompt says ~68 s: 32 s stereo,
      32 s mono, 4 s stereo and quieter (volume 50), and the live wall window goes from 55-90 s to
      60-100 s (68 s of sound plus start-up; still catches a run that is far too fast or stalls).
      audtone.run's 4500 already has 10 % over 4076 and stays (only a guard).
    - **N5, legal-scan in two strengths (amends #11, #19, #27, #60).** Check 2 is split: the strong
      signatures (SCPH-xxxxx, rom0:OSDSYS, "PlayStation 2 BIOS") are excused only in the tracking
      .md files, docs/*.md and legal-scan.sh itself; ROMVER keeps the old exclusions (HLE/IOP
      sources, sif_test, fileio_test, and the libcglue-linked ELFs under autotests(-own), samples,
      gskit, doom). All of those contain ROMVER and nothing stronger (grepped every tracked ELF), so
      the same narrowing applies to all four ELF families, not only doom. Negative test in a scratch
      clone: appending each strong signature to doom.elf now fails check 2; the old script let it
      through.
    - **N6, licensing of the Doom package and the archive identity (amends #56, #60, #62).**
      doom-gate.py winpkg (and so m4-gate's doom package, which now refuses an out/doom-win without
      them) adds DOOM-LICENSE-GPL-2.txt (= tests/elf/doom/LICENSE), SOURCE.txt (doomgeneric URL,
      commit, archive URL, archive and tree sha256; the recomp commit) and source/ with the layer
      (LICENSE, doomgeneric_ps2.c, dg_common.h, engine.list) and the two build files that fetch,
      check and compile it (tests/elf/doom.mk, tools/doom-archive-check.sh; recomp's own files,
      included as build scripts, not relicensed: whether GPL-2's "scripts used to control
      compilation" requires them under GPL-2 when the package leaves the developer's machines is part of
      the open Q13). The recomp runtime inside doom.exe is still Q13. **Archive identity:** the
      doomgeneric archive sha256 was trust-on-first-use, and GitHub has re-compressed archives
      before. New tools/doom-archive-check.sh (used by doom-fetch.sh, doom.mk, doom-native.sh)
      accepts the recorded archive sha256, or else the extracted tree's sha256
      6d7835a27e8764a3a8280e76e9e75897070d813e63952ce7abfecac6ff3dde77 (sha256 of the LC_ALL=C-sorted
      `sha256sum` lines of the 212 regular files under doomgeneric-<commit>/; equal on the host, in
      recomp-build and in recomp-ps2dev), naming a re-archive; recorded in TARGETS #5 / LICENSES.
      Tested: the cached archive (archive match), a locally re-packed tar.gz of the same tree
      (accepted on tree identity), one with a changed README (rejected). `make elf` rebuilds every
      ELF byte for byte through the new check.
69. **Q13 decided: GPL-2 Doom is test-only (2026-10-21).** doom.elf /
    doomdemo.elf and every recomp translation of them (doom.exe, doomdemo.exe, the Doom Windows
    packages) stay test material for this repo's own checks. They are never
    distributed or published (#70: the ELFs are no longer committed at all). This settles both the GPL-2 + AFL-2.0 static-link question and the
    build-scripts addendum (doom.mk, doom-archive-check.sh are not relicensed).

## 2026-12 — publication

70. **Published under the MIT License; the Doom ELFs are built, not committed; CI on GitHub-hosted
    runners (2026-12).** recomp's own code is MIT (LICENSE, NOTICE), superseding #25's
    all-rights-reserved licence; the vendored ps2emu pieces (#4) are MIT in the public `pomegranate`
    repo. tests/elf/doom/ stays GPL-2 under its own LICENSE (#56). The GPL-2 test ELFs
    tests/elf/bin/doom/{doom,doomdemo}.elf are no longer in the repository or its history, in
    keeping with #69: `make doom-elf` (or `make elf`) builds them from the pinned doomgeneric commit
    in recomp-ps2dev (tests/elf/doom.mk), and tests/elf/bin/doom/SHA256SUMS still pins their bytes.
    `make check` never needed them. tools/doom-gate.sh checks them against that manifest first and,
    when they are absent, prints DOOM_GATE_SKIP and exits 0; tools/m4-gate.sh then skips the Doom
    gate as with --no-doom (row 5 "not a gate run", so the verdict is M4_GATE_FAIL). CI:
    .github/workflows/ci.yml runs `make check` through docker compose on GitHub-hosted runners, as
    on a developer machine, plus a job that builds the Doom ELFs and checks them against the
    manifest; it is started by hand (workflow_dispatch) until it has been seen to pass. This
    supersedes the self-hosted runner of #32 and #52. The commits in docs/m4-windows.tsv and in this
    file were rewritten to the published history's hashes where the commit was kept.
