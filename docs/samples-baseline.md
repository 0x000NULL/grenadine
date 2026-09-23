# ps2sdk samples baseline (M2.1, 2026-09-23)

This baseline records where the recompiler stops on the ps2sdk sample programs that exercise the
EE kernel and host: I/O (TARGETS.md #2). It also covers two small own programs for the kernel
paths that no sample reaches. It measures a starting point and is not a pass rate. The ordered
M2 work list is further down, as the M1 list was in docs/autotests-baseline.md. No HLE was
implemented for this baseline.

## Inputs

- **Source.** The samples installed by the ps2dev image (`$PS2SDK/samples`, image
  `sha256:79c24d37...daf6`, built 2026-09-22T16:14Z). Every sample directory used here is
  byte-identical to ps2sdk `3304cd864748ce40b1ff9fb41cc5a700f5e573a0`, which was
  `origin/master` when the image was built. The check compared the `.c` files, each upstream
  `Makefile.sample` against the installed `Makefile`, and `Makefile.eeglobal`/`Makefile.pref`
  against their `_sample` originals. The comparison used the reference clone in
  `/work/build/ref/ps2sdk`, outside the repo tree.
- **Build.** `tests/elf/samples.mk` (included from `tests/elf/Makefile`; `make elf`) copies each
  sample to `/tmp/ps2sdk-samples-build` in `recomp-ps2dev`. It then runs the sample's own
  Makefile with `make -r -C <dir>`, as the image's `samples/Makefile` does, with **no variable
  overrides**. Outputs go to `tests/elf/bin/samples/<name>.elf`, with the manifest
  `tests/elf/bin/samples/SHA256SUMS`, which the TARGETS.md #2 row points to. The scratch path
  is fixed because `-gdwarf-2` records the compile directory.
- **Own programs.** `tests/elf/ee/kthread.c` and `kintr.c` are our code. Each is built by a
  generated two-line Makefile that includes the same `Makefile.pref` and `Makefile.eeglobal`,
  so they get the same flags, crt0 and libraries as the samples. Their `.expected` files are
  **derived from EE kernel semantics, not captured on hardware** (see "Own programs").
- **Host data.** The `input` rule in regress's Makefile writes `testfiles/dummy`
  (`hello world\n`). It is kept as `tests/elf/bin/samples/host/testfiles/dummy` for the M2
  host: work.
- **Reproducibility.** A first `make -C tests/elf samples` was followed by `samples-clean` and
  a second build. The two runs produced identical `SHA256SUMS` (sha256 `3e45c693...d40f`), and
  `sha256sum -c` passed on all 13 entries. The ELFs are 170 KB (graph, stripped by its
  Makefile) to 1.5 MB (the rest keep symbols and compressed DWARF).
- **Legal.** libcglue embeds `rom:ROMVER`, so `tools/legal-scan.sh` check 2 excludes
  `tests/elf/bin/samples/*.elf`, as it does for the autotests (DECISIONS #19). Check 5 accepts
  an ELF there only when `SHA256SUMS` names it. Both extensions were tested in both directions
  on a temporary index: LEGAL_OK with the manifest present, and a failure when either the
  manifest line or the exclusion is removed.

## Survey: every EE sample in the image

The image's `samples/Makefile` lists 38 EE sample directories. `hello`, `cpp-hello`, `mpeg`,
`rpc/camera`, `rpc/memorycard` and `ioprpgen` are outside that list and were also tried. Of
all 44, 41 build. `hello` and `cpp-hello` are ERL modules that need the removed `-mno-crt0`,
and `rpc/camera` hits `#error "Using fio/fileXio functions directly in the newlib port"`.

**Static scan.** The scan is the DECISIONS #11 method with one addition:

- Every `syscall` is paired with the preceding `li v1,N` or `addiu v1,zero,N`.
- A depth-first walk in program order starts from the entry point and the `.ctors` entries.
- A second pass also starts from every function whose address is built with `lui` plus
  `addiu`/`ori`. These are the address-taken functions: handlers, alarm callbacks and thread
  entries.
- MMIO accesses are found as a `lui` of `0x1000`-`0x1200` or `0xb000`-`0xb200` followed by a
  load or store off that register, in reached functions only. This is a heuristic: register
  addresses that come from tables are missed.

Every ps2sdk-linked ELF shares one crt0 and libkernel base:

- **Syscalls:** SetupThread, SetupHeap, FlushCache, SetSyscall, Copy, GetEntryAddress,
  AddIntcHandler, _EnableIntc, CreateSema, CreateThread, StartThread, GetThreadId,
  ChangeThreadPriority, DeleteSema, Get/SetOsdConfigParam, WaitSema, SignalSema, EndOfHeap,
  PollSema, RemoveIntcHandler, _DisableIntc, GetMemorySize, _InitTLB, _SetTLBEntry, KExit,
  the four DMAC handler/enable calls, the Sif* calls and GetOsdConfigParam2.
- **Address-taken syscalls:** iSignalSema, _iWakeupThread, _iGetThreadId, WakeupThread,
  RotateThreadReadyQueue, SuspendThread, ExitThread, iReleaseWaitThread and iSifSetDChain.
- **Hardware:** `InitAlarm` reads T3_MODE, `InitTimer`/`_ps2sdk_init_timer` programs TIMER2
  and installs an INTC_TIM2 handler, and sifcmd touches DMAC ch5 and D_STAT.

The "adds" column lists only what a sample needs beyond this base. `nanoHelloWorld` and
`noPatchedHelloWorld` are the only samples that drop part of it:
`DISABLE_PATCHED_FUNCTIONS`/`DISABLE_TimerSystemTime` remove the kernel patches, TIMER2 and
pthread.

| sample | what it exercises | adds (syscalls; hardware) |
|---|---|---|
| kernel/timer_alarm | two libkernel `SetTimerAlarm` alarms (2 s, 1.414 s) re-armed from the main loop; handler sets a flag | TIMER2 compare interrupt (INTC 11), T2 COUNT/MODE/COMP |
| kernel/timer_alarm_stop | as above, and the 5 s callback calls `iReleaseTimerAlarm` on the 2 s alarm | same |
| kernel/timer_alarm_sleep | `DelayThread(350 ms)` loop: CreateSema, SetTimerAlarm, WaitSema, iSignalSema from the TIM2 handler | same |
| kernel/systemTime | `GetTimerSystemTime` diff loop | T2 COUNT and the overflow interrupt |
| kernel/noPatchedHelloWorld | printf loop without the kernel patches | no SetSyscall/Copy; TIMER2 only |
| kernel/nanoHelloWorld | printf loop, newlib-nano, no patches, no timer, no pthread | minimal crt0 path (no INTC handler at all) |
| libcglue/nanosleep | `nanosleep` 1..10 s and `clock()` arithmetic, then SleepThread; SCREEN_DEBUG=1 by default (init_scr, sleep(3)) | GsPutIMR, SetGsCrt, SleepThread; GS priv (CSR, PMODE/DISPLAY), VIF1, DMAC ch2 GIF |
| libcglue/regress (ps2tests) | 14 newlib stdio tests on host: (fopen/fgets/fread/fwrite/fseek/stat/mkdir/rmdir/opendir/readdir/rewinddir/open), then `sleep(10)` loop | fileio RPC: open, close, read, write, lseek, remove, mkdir, rmdir, dopen, dclose, dread, getstat |
| libcglue/rewinddir | getcwd, opendir/readdir/rewinddir on host:, SleepThread; SCREEN_DEBUG=1 | as nanosleep, plus the fileio dopen/dread family |
| libcglue/timezone | `getenv("TZ")`, time/localtime loop with sleep(1) | as nanosleep, plus RTC through libcdvd (`ps2time`) |
| libcglue/mem_test | 64 MB mode probe, malloc limits, memory pattern test, SleepThread | GetMemoryMode (0x86), SetMemoryMode (0x85), MachineType (0x7e); GS via init_scr |
| debug/helloworld, debug/callstacktest | init_scr text, sleep(5/10); a `ps2GetStackTrace` walk | GsPutIMR, SetGsCrt; GS priv, VIF1, DMAC ch2 |
| graph | libgraph init, `draw_clear` + 20 sprites per frame, `graph_wait_vsync` (**polls GS CSR VSINT**), `draw_wait_finish` (polls CSR FINISH) | ResetEE, SetGsCrt, GsPutIMR, SleepThread; GS priv, DMAC ch2 GIF (normal mode) |
| draw/cube, draw/teapot, draw/texture | libdraw/libgraph 3D with DMA chains | as graph plus `_iEnableDmac`/`_iDisableDmac` (libdma handler), DMAC chain mode |
| draw/vu1 | VU1 microprogram via VIF1 | as draw plus VIF1/VU1 (M5) |
| font | libfont over libdraw; host:impress.ini | as graph |
| libgs/doublebuffer, libgs/draw | libgs double buffering, `GsVSync` (**polls CSR**) | SetGsCrt, GsPutIMR, `_GetGsDxDyOffset` (0x80); GS priv, DMAC ch2, VIF1 |
| ioprpgen | IOPRP image build + IOP reboot | SifDmaStat, SifStopDma (0x6b); IOP reset |
| libprofglue/basic, custom | gprof: printf of primes and sqrt, gmon.out to host: | TIMER2 profiling handler; host: write |
| mpeg | libmpeg decode | IPU, DMAC ch3/ch4/ch9, D_ENABLE |
| network/tcpip-basic, tcpip-dhcp; rpc/tcpips/ee-echo | ps2ip / DEV9 / SMAP IRX over SIF | SetAlarm (0xfc), TerminateThread, DeleteThread, SifStopDma, SifDmaStat; SifExecModuleBuffer |
| rpc/audsrv/{playadpcm, playcdda, playwav, playwav2, testcd} | audsrv IRX; host:*.wav | TerminateThread, DeleteThread, SifDmaStat; loadfile + audsrv RPC (M4) |
| rpc/filexio | IOP reset, iomanX + fileXio IRX from buffers, printf loop | SifStopDma, SifDmaStat; SifIopReset, loadfile ExecModuleBuffer, fileXio RPC |
| rpc/memorycard | `rom0:XSIO2MAN`/`XMCSERV`, mc0: I/O | SleepThread; loadfile + mcserv (M4) |
| rpc/pad, rpc/padx, rpc/mtap | `rom0:SIO2MAN`/`PADMAN`, pad polling | SleepThread; loadfile + padman (M4) |
| rpc/poweroff | host:poweroff.irx, callbacks | TerminateThread, DeleteThread, SleepThread |
| rpc/ps2snd | ps2snd IRX streaming | SleepThread |
| rpc/remote | RMMAN IRX, init_scr | SifStopDma, GsPutIMR, SetGsCrt |

The static scan finds none of these anywhere in the sample corpus: explicit thread scheduling
(priorities, Rotate/Suspend/Resume/ReferThreadStatus), `ReferSemaStatus`, an INTC VBLANK
handler, the kernel's own `iSetAlarm`/`ReleaseAlarm` (only the network samples reach
`SetAlarm`, from the ps2ip IRX glue), and a user DMAC completion handler. The samples' alarms
are libkernel's `SetTimerAlarm` on TIMER2, and their "vsync waits" poll GS CSR.

## Choice (10 programs)

| name | source | M2 gate item |
|---|---|---|
| timer_alarm | kernel/timer_alarm | alarms (libkernel TIMER2 alarm), INTC TIM2 handler |
| timer_alarm_stop | kernel/timer_alarm_stop | iReleaseTimerAlarm from a handler |
| timer_alarm_sleep | kernel/timer_alarm_sleep | thread blocks in WaitSema, woken by iSignalSema from an interrupt (DelayThread) |
| systemTime | kernel/systemTime | TIMER2 count and overflow interrupt, the time base behind every libc clock |
| nanosleep | libcglue/nanosleep | nanosleep + `clock()`; the first GS kernel calls (init_scr) |
| regress | libcglue/regress | host: file I/O through the fileio RPC (the self-checking one) |
| rewinddir | libcglue/rewinddir | host: directory I/O (dopen/dread) |
| graph | graph | vsync-driven waits (CSR VSINT), GIF DMA, SetGsCrt/GsPutIMR/ResetEE |
| kthread | own, tests/elf/ee/kthread.c | threads (priorities, preemption, Rotate, Suspend/Resume, Sleep/Wakeup, ReferThreadStatus, Delete), semaphores (Wait/Signal/Poll/ReferSemaStatus) |
| kintr | own, tests/elf/ee/kintr.c | INTC VBLANK handler + iWakeupThread, kernel SetAlarm/ReleaseAlarm, iSetAlarm + iSignalSema from an alarm callback, DMAC toSPR handler |

Several samples were left out:

- The GS drawing samples (draw/*, font, libgs/*, vu1) are M3/M5 material; graph stands in for
  vsync waits.
- All rpc/* samples need IRX loading and IOP modules (M4).
- The network and mpeg samples are out of scope for M2.
- `noPatchedHelloWorld` and `nanoHelloWorld` only print in an endless loop. Their crt0
  variant is still worth one smoke run once `--frames N` works.

## Method

The tool was built with `docker compose run --rm -e BUILD_DIR=build/t31 build make build`
(linux-release, ninja -j3). Each ELF then went through
`recomp build <elf> --platform ps2 --target x86_64-linux --out build/t31/samples --rounds 1 --no-translate --no-package`,
and the linked binary was run as `timeout 30 <bin> --headless` from an empty working
directory. `recomp build` exits 1 whenever its stage-6 profile run of the guest exits non-zero.
That run has its own 120 s cap, so samples that never end take about 2 min to build.

Exit codes: `ps2/interp.h` (250 unhandled syscall, 253 unimplemented, ...) and `ps2/kernel.h`
(249 deadlock, 248 RPC livelock, 247 kernel fault). 124 is `timeout`.

## Results

| name | recomp build (stages 1-5) | exit | ends by itself? | first blocker (stderr, besides the common lines below) | stdout bytes |
|---|---|---|---|---|---|
| timer_alarm | linked (profile timed out) | 124 | no: spins in `while(1)` waiting for flags that only the TIM2 handler sets | none: no TIMER2 interrupt is ever raised, so no alarm fires and nothing prints | 0 |
| timer_alarm_stop | linked (profile timed out) | 124 | no (same) | none (same) | 0 |
| timer_alarm_sleep | linked | 249 | yes, by deadlock detection | `kernel: deadlock: no runnable thread and no pending interrupt` / `thread 1 (priority 1) waits on semaphore 19 (count 0)` / `thread 2 (priority 0) waits on semaphore 1` (DelayThread's sema; the alarm never fires) | 0 |
| systemTime | linked (profile timed out) | 124 | no: prints forever (on hardware too) | none; T2_COUNT reads 0, so every line is `Diff: 0 clocks` | 13,783,040 in 30 s |
| nanosleep | linked | 250 | stops | `recomp: unhandled mmio write 0x1000a080/a000/a030/a010/a050/a040` (DMAC ch2 GIF SADR/CHCR/TADR/MADR/ASR1/ASR0), `unhandled mmio write 0x12001000` (GS CSR), `kernel: syscall 113 (GsPutIMR) is not modelled`, `interp: unhandled syscall 113 at pc=0x001108e4` (init_scr, before main prints) | 0 |
| regress | linked | 249 | yes, by deadlock detection (`sleep(10)` never returns) | `iop: fileio open (no filesystem at M1) 0x00000000: host:/testfiles/dummy`; fileio functions 0xc (getstat), 7 (mkdir), 8 (rmdir), 9 (dopen) `returns -EIO`; then the deadlock in `sleep(10)` (thread 1 on semaphore 24) | 870: `Running 14 tests`, 13 FAILURE, test 14 (failed open) SUCCESS, `Total failures: 13` |
| rewinddir | linked | 250 | stops | same as nanosleep: GIF/GS MMIO, then `unhandled syscall 113 (GsPutIMR) at pc=0x00111604` | 0 |
| graph | linked (stripped ELF: discover found 418 functions statically, symtab 0) | 250 | stops | `unhandled mmio write 0x1000a040/a050/a080` (GIF DMA), `0x12001000` (CSR), `unhandled syscall 113 (GsPutIMR) at pc=0x00109564` | 0 |
| kthread | linked, `recomp build` exit 0 | 0 | yes (Exit) | none | 133, **equal to kthread.expected** |
| kintr | linked | 249 | yes, by deadlock detection | deadlock in phase 1: `thread 1 (priority 3) waits on semaphore 19`, `thread 3 (priority 2) status 0x4 wait 1` (the waiter sleeps; no VBLANK interrupt is ever raised) | 0 |

Common stderr lines in all ten runs, in this order:

```
recomp: unhandled mmio read 0x10001810      T3_MODE (InitAlarm: "patch the kernel alarms unless T3 runs")
kernel: SetSyscall (116) HLE: records the vector ...
kernel: GetEntryAddress (91) HLE: returns ... else 0
kernel: AddIntcHandler (16) HLE: recorded; no INTC interrupt is raised at M1   (INTC_TIM2)
recomp: unhandled mmio read 0x10001010      T2_MODE  (InitTimer)
recomp: unhandled mmio write 0x10001000     T2_COUNT
recomp: unhandled mmio write 0x10001020     T2_COMP
recomp: unhandled mmio write 0x10001010     T2_MODE
recomp: unhandled mmio read 0x10001000      T2_COUNT (GetTimerSystemTime)
iop: iopheap load (no ROM / host files) 0x00000003: rom:ROMVER
```

`--frames N`: the runtime accepts it but ignores it. The samples that never end on hardware
(timer_alarm, timer_alarm_stop, systemTime, regress's "I am alive" loop, graph's render loop)
and the ones that park in `SleepThread` (nanosleep, rewinddir: on hardware they idle forever;
here the deadlock rule turns that into exit 249) need `--frames N` (stop after N virtual
VBLANKs) before they can have a byte-exact expected and a state hash. timer_alarm_sleep
prints forever too once alarms work. kthread and kintr call Exit.

**Expected files.** kthread and kintr have derived ones (below). No ps2sdk sample gets a
provisional expected: none of them prints anything checkable today (the only output is
regress's 13 failures, which are HLE gaps, not truths). regress is the natural first one once
host: works: every test prints `SUCCESS: all checks passed` except the two `stat` lines, whose
mode and mtime come from the host directory. That output is human-checkable from
`stdio_tests.c`.

## M2 work list, grouped (order = order the samples hit it)

1. **TIMER2 + INTC TIM2** (blocks timer_alarm, timer_alarm_stop, timer_alarm_sleep,
   systemTime, and every `sleep`/`nanosleep`/`DelayThread`/`clock`/`time` in all ps2sdk
   programs, including regress's `sleep(10)`):
   - Registers T2_COUNT/MODE/COMP at 0x10001000/10/20, driven by the virtual clock at
     BUSCLK/256 (MODE CLKS=2, set by `InitTimer(2)`).
   - Compare-equal interrupt (CMPE bit 8, EQUF bit 10) and overflow interrupt (OVFE bit 9,
     OVFF bit 11), with write-1-to-clear flags, ZRET, CUE.
   - INTC I_STAT/I_MASK at 0x1000F000/10, raising cause 11.
   - Delivering INTC handlers (`AddIntcHandler2` passes `arg`; the handler returns through
     `ExitHandler`), which the kernel HLE records today but never raises.
   - TIMER0/1 are identical and cheap to add in the same step.
2. **Idle and clock advance.** When every thread waits and a timer or alarm event is
   scheduled, the kernel must advance the virtual clock to that event instead of reporting
   deadlock (249). timer_alarm_sleep, regress and kintr all hit this. Deadlock stays the answer
   only when nothing is scheduled.
3. **T3 / kernel alarms**: `SetAlarm` 0xfc, `iSetAlarm` -0xfd, `ReleaseAlarm` 0xfe and
   `iReleaseAlarm` -0xff (the patched slots ps2sdk's `InitAlarm` installs), plus `_SetAlarm`
   0x18 and `_ReleaseAlarm` 0x19. Time is in H-sync ticks, and the EE kernel reserves TIMER3
   (counting HBLANK) for them. T3_MODE reads must say "not running" (bit 7 clear) so the patch
   path is taken, which is what happens today. Needed by kintr phase 2 (and ps2ip).
4. **VBLANK**: INTC VBLANK_S (2) and VBLANK_E (3) at the NTSC field rate (virtual clock), plus
   GS CSR VSINT (bit 3, write-1-to-clear) and FIELD. graph (`graph_wait_vsync`), libgs
   (`GsVSync`) and debug `init_scr` poll CSR; kintr phase 1 uses the INTC handler. Also CSR
   FINISH (bit 1), which `draw_wait_finish` polls after a GIF FINISH register write (graph).
5. **GS kernel calls**: `GsPutIMR` 0x71 (first blocker of nanosleep, rewinddir and graph),
   `GsGetIMR` 0x70, `SetGsCrt` 0x02 and `ResetEE` 0x01 (graph), `_GetGsDxDyOffset` 0x80
   (libgs), and the GS privileged registers written by `init_scr`/`graph_initialize` (CSR
   0x12001000, PMODE 0x12000000, DISPLAY/DISPFB 0x12000070-a0) as storage.
6. **DMAC GIF channel 2 + DMAC handlers**:
   - ch2 CHCR/MADR/QWC/TADR/ASR0/ASR1/SADR (0x1000A000-80), normal and chain mode. Until M3
     the GIF payload can be consumed without drawing, but completion (CHCR STR clear, D_STAT
     CIS2) must happen or `dma_wait_fast` spins.
   - Channel 9 toSPR (0x1000D400-80) for kintr phase 3.
   - General CIS delivery for every channel. Today only ch5 (SIF0) raises.
   - VIF1 registers written by `init_scr` (0x10003F80-D0).
7. **fileio RPC on a host: directory** (regress, rewinddir):
   - open/close/read/write/lseek/remove/mkdir/rmdir/dopen/dclose/dread/getstat (function
     numbers 0-12) against a directory the runtime maps to `host:`.
   - libcglue builds `host:/testfiles/dummy` from its cwd. The HLE's argv is empty
     (argc = 0), so the cwd defaults to `host:/`. `tests/elf/bin/samples/host/` is laid out
     for that.
8. **Thread/semaphore calls not yet reached**: the kernel HLE already serves everything
   kthread uses (it passes). Beyond that, the survey needs TerminateThread/DeleteThread
   (implemented, not exercised), and `iWakeupThread` of the *running* thread, which libkernel
   routes through the top thread (`TOP_REQ_WAKEUP`, an iSignalSema on its semaphore).
9. **Later / out of M2 scope**, kept for completeness:
   - `GetMemoryMode` 0x86, `SetMemoryMode` 0x85, `MachineType` 0x7e (mem_test).
   - `SifStopDma` 0x6b, `SifDmaStat` usage, and IOP reset plus `SifExecModuleBuffer`
     (filexio, ioprpgen, network, audsrv).
   - The RTC via libcdvd `sceCdReadClock` (timezone; `_libcglue_rtc_update` calls `ps2time`).

## Own programs: why every expected line is right

Both programs log events into memory and print only at the end, after every other thread has
exited and every handler is removed. On hardware, printf blocks in WaitSema inside
`SifCallRpc` for an IOP-latency-dependent time, and lower-priority threads could run during
that wait. Keeping printf out of the measured part makes the order depend only on kernel
rules. The rules used, from ps2sdk's `kernel.h`/`thread.c` and the EE kernel's documented
behaviour:

- **R1.** Lower number means higher priority, and the highest-priority ready thread runs.
- **R2.** A synchronous call that makes a higher-priority thread ready switches to it at once.
  A thread of equal or lower priority is only queued, at the tail of its priority.
- **R3.** WaitSema on count 0 blocks. SignalSema with a waiter wakes it (R2 applies), and
  without a waiter it increments the count.
- **R4.** SleepThread with wakeup count 0 blocks, and WakeupThread readies the thread (R2).
- **R5.** RotateThreadReadyQueue(p) moves the running thread (priority p) to the tail of p's
  queue.
- **R6.** SuspendThread of a ready thread gives THS_SUSPEND. ResumeThread makes it ready again
  (R2).
- **R7.** CreateThread and ExitThread leave a thread THS_DORMANT (0x10). A blocked thread is
  THS_WAIT (0x04), a queued one THS_READY (0x02) and a suspended one THS_SUSPEND (0x08)
  (`kernel.h` THS_* values).
- **R8.** ps2sdk's InitThread leaves main at priority 1 and a priority-0 "top" thread blocked
  on its own semaphore. Only i-variant requests wake it, and kthread makes none.

`kthread.expected` line 1 (main at 10, A at 5, B at 20):

| token | why |
|---|---|
| `m1 A=10` | A created, not started (R7) |
| `m2` | StartThread(B, 20) only queues B (R2) |
| `a1` | StartThread(A, 5) switches to A at once (R2) |
| `m3 A=04` | A blocked in WaitSema on count 0 (R3, R7) |
| `a2` | SignalSema wakes A, which outranks main (R3, R2) |
| `m4 A=04 B=02` | A sleeps (R4). B is still queued behind main |
| `a3` | WakeupThread(A) switches to A (R4, R2). A exits |
| `m5 A=10` | A exited (R7) |
| `m6` | ChangeThreadPriority(B, 10) queues B behind main, equal priority, no switch (R2) |
| `b1` | main's Rotate(10) puts main behind B (R5) |
| `m7` | B's Rotate(10) puts B behind main (R5) |
| `B=08` | SuspendThread of a ready B (R6) |
| `m8` | Rotate(10) with only main ready at 10: main continues (R5) |
| `B=02` | ResumeThread readies B at 10, no switch (R6, R2) |
| `b2 b3` | main sleeps (R4). B runs, WakeupThread(main) readies main at equal priority with no switch (R2), then B exits |
| `m9 B=10` | main runs again; B dormant (R7) |
| `p- c=01 p+ c=00` | PollSema on 0 fails; SignalSema with no waiter makes the count 1 (R3); PollSema then takes it |
| `da db ds` | DeleteThread of dormant threads and DeleteSema succeed (only the sign is printed) |

Line 2, `kthread: done`, is printed unconditionally. Today's HLE produces exactly these 133
bytes. That confirms the HLE agrees with these rules, **not** with hardware.

`kintr.expected` line 1 is `v0 w v3 rc B A D d`:

| token | why |
|---|---|
| `v0` | The waiter (priority 2) is started below main (1) and only queued (R2). main then drops to 3, the waiter runs and sleeps (R4), and main continues |
| `w` | On the third VBLANK-start interrupt the handler calls iWakeupThread(waiter). The waiter is not the current thread, so libkernel issues `_iWakeupThread` directly. The waiter outranks main (blocked in WaitSema anyway), runs, logs, then SignalSema wakes main (lower priority, queued) and the waiter exits |
| `v3` | The handler has counted at least 3 VBLANKs. Only `>= 3` is printed, never the exact count |
| `rc` | Alarm C (50 H-sync ticks) is released right after SetAlarm, in the same thread with no blocking call in between, so it cannot have fired |
| `B A` | Alarms fire in time order: B at 100 ticks, then A at 200 |
| `D` | B's callback schedules D with iSetAlarm 300 ticks after B fires (at about 400), so it fires after A. D's iSignalSema wakes main |
| `d` | The toSPR DMA copies the 4 qwords (FlushCache(0) wrote the source back first). Its completion raises the ch9 handler, which signals main, and the scratchpad words match |

Line 2 is `kintr: done`. Nothing in either line depends on how long anything takes, only on
the order the kernel guarantees.

## Determinism: what depends on time (inputs for the M2 "deterministic hash")

Read from ps2sdk ee/kernel (timer.c, timer_alarm.c, alarm.c, delaythread.c, thread.c,
initsys.c), ee/libcglue (sleep.c, rtc.c, glue.c `_times`/`_gettimeofday`), ee/graph,
ee/draw and ee/libgs:

1. **No time slicing.** The EE kernel never rotates threads on a timer. A switch happens only
   at a kernel call or when an interrupt handler's i-call readies a higher-priority thread.
   Scheduling is therefore deterministic *iff* interrupts are delivered at deterministic
   points.
2. **The TIMER2 time base** (`InitTimer(2)`: BUSCLK/256, 147.456 MHz / 256 = 576 kHz) feeds
   `GetTimerSystemTime`, `clock()`, `times()`, `gettimeofday()`, `SetTimerAlarm`,
   `DelayThread`, `nanosleep`, `sleep` and `usleep`. T2 COUNT must be a pure function of the
   virtual cycle counter (EE cycles / 2 = BUSCLK). `SetNextComp` groups alarms closer than
   0x200 BUSCLK and forces a compare at COUNT + gap when an alarm is already due. That changes
   *which* compare raises *when*, so COUNT at the moment of a register read must match what
   the guest computed.
3. **Kernel alarms** (SetAlarm & co.) count H-sync lines on TIMER3. That needs a fixed
   HBLANK period in virtual cycles: NTSC 15734 Hz, about 9372 BUSCLK per line
   (`kHBLNK_NTSC`).
4. **VBLANK** start and end at a fixed virtual period (NTSC 59.94 Hz field) drive the INTC
   causes 2/3 and GS CSR VSINT/FIELD. Every "wait for vsync" loop in graph/libgs/init_scr spins
   until the virtual clock reaches the next field. The spin count is part of the state, so the
   virtual clock must advance by the same amount per spin iteration in every run.
5. **Interrupt delivery point.** The pending check has to happen at safe points chosen by the
   virtual clock (PLAN: back-edges and calls poll a pending word; STATUS M2 note). The
   interpreter accounts cycles per instruction and translated code per block. An interrupt
   can therefore land at a different instruction in the two modes, and the state (e.g. how
   many `while(flag)` iterations timer_alarm ran) differs between modes. The hash must be
   defined **per mode** (run-to-run stable), and cross-mode equality can only be required
   for timing-independent output (like the two own programs).
6. **Idle.** When no thread can run, the clock must jump to the next scheduled event (timer
   compare, alarm, VBLANK, DMA completion) instead of spinning on wall time. The jump
   distance is a function of the virtual state only.
7. **IOP/SIF latency.** The HLE answers RPCs synchronously with zero latency, and DMA
   completes instantly. That is deterministic already, but it differs from hardware, where a
   printf lets lower-priority threads run. Keep it zero, or make it a fixed virtual-cycle
   cost.
8. **Wall-clock sources to pin**: the RTC read by `_libcglue_rtc_update` (libcdvd
   `sceCdReadClock` RPC; timezone/time() samples), and the OSD config (already fixed:
   English, GMT). Under `--deterministic`, vsync pacing must not let host sleep time leak into
   the guest.
9. **Stop criterion.** Most samples never end. `--frames N` has to stop the guest after N
   virtual VBLANKs and hash at that exact point (Ctx + RAM + kernel/SIF state + stdout). Until
   it is honoured, only exiting programs can be hashed.
10. **Already deterministic**: thread/semaphore scheduling without interrupts (kthread passes),
    COP0 Count/perf counters (cycle-derived, DECISIONS #16), heap/stack placement (fixed by
    SetupThread/SetupHeap), and the libkernel alarm-patch decision (T3_MODE reads 0).

## Status after M2.2 (2026-09-23)

M2.2 added the virtual clock, TIMER0-3, INTC, VBLANK, GS CSR vsync bits, interrupt delivery at
safe points, the idle clock advance, kernel alarms and `--frames N` (DECISIONS #20). Runs:
`recomp build <elf> ... --rounds 1 --no-translate` (interp) and `--rounds 2` (translated), then
`<bin> --headless --frames N [--no-translate]` from an empty directory. `--frames 600` is
600 NTSC fields = cycle 2952069120 = 10.01 s of guest time.

| name | interp | translated | ends how | stdout |
|---|---|---|---|---|
| timer_alarm | exit 0 | exit 0, same bytes | `--frames 600` (never ends on hardware) | 12 lines, see below |
| timer_alarm_stop | exit 0 | exit 0, same bytes | `--frames 600` | 4 lines |
| timer_alarm_sleep | exit 0 | exit 0, same bytes | `--frames 600` | 28 lines |
| systemTime | exit 0 | exit 0, different numbers | `--frames 600` / `--frames 30` | `Diff: N clocks` lines |
| nanosleep | exit 0 | exit 0, same bytes | `--frames 3600` (it ends in SleepThread, which idles forever) | 16 lines incl. "nanosecond looks to works properly" |
| kthread | exit 0 | exit 0, same bytes | Exit | equal to kthread.expected |
| kintr | exit 0 at `--frames 10`, no stdout | same | blocked in phase 3 | nothing yet: DMAC ch9 (toSPR) is M2.3 |

**Why each output is right** (derivable from the sample source; proposed expected files, not
frozen: M2.6 freezes them after review):

- **timer_alarm** re-arms a 2 s and a 1.414 s libkernel TIMER2 alarm from its main loop and
  prints when a callback set the flag. Within 10.01 s the 1.414 s alarm fires at 1.41, 2.83,
  4.24, 5.66, 7.07, 8.49, 9.90 s (7 lines) and the 2 s one at 2, 4, 6, 8, 10 s (5 lines); the
  printed order is the time order: `s 2 s 2 s s 2 s 2 s s 2` (s = "Hello there, sqrt(2) second
  tick!", 2 = "Hello there, 2 second tick!"). Proposed expected: exactly those 12 lines at
  `--frames 600`.
- **timer_alarm_stop**: the 2 s alarm fires at 2 and 4 s; the 5 s alarm fires at 5 s and its
  callback releases the pending 2 s alarm (due at 6 s), so `flag` is never set again and the
  2 s alarm is never re-armed; the 5 s alarm fires again at 10 s. Output: `2s alarm triggered!`
  x2, then `5s alarm triggered!` x2.
- **timer_alarm_sleep**: `DelayThread(350 ms)` + printf in a loop: floor(10.01 / 0.35) = 28 lines
  of `Hello there, 350ms tick!` (the 29th would be at 10.15 s).
- **systemTime** prints the TIMER2 (BUSCLK/256) time between two `GetTimerSystemTime` calls
  around a printf. The first diff is 0 (two reads inside one 256-BUSCLK tick), then 1024-1792
  BUSCLK per iteration, always a multiple of 256: the cost of one printf in virtual cycles. The
  numbers depend on the per-block cycle estimates, so the two modes differ (as timing may); both
  are run-to-run stable. At `--frames 30` both modes print 46321 lines.
- **nanosleep** (with SCREEN_DEBUG's init_scr and sleep(3)): `Waiting 1..10 second...`, then
  `Checking if we have waited 55 seconds...`, `We have waited: 55002 milliseconds` (1+...+10 s of
  nanosleep plus 2 ms of printf/scr_printf work measured with `clock()`), and
  `nanosecond looks to works properly` (error 2 ms < the sample's 5 ms tolerance). 58.0 s of guest
  time; `--frames 3600` (60.06 s) covers it, after which the program sleeps forever.
- **kintr**: tests/unit/timer_test.cpp runs kintr.elf in the interpreter and reads its
  in-memory log: `v0 w v3 rc B A D ` (phases 1 and 2 exactly as kintr.expected). Phase 3 writes
  D9_SADR/MADR/QWC/CHCR (logged as unhandled MMIO) and waits for the channel 9 completion
  interrupt, which M2.3 provides; the program prints only at the end, so both `.expected` lines
  are still missing. The missing token is the final `d`.

**What changed for the baseline's blockers:** the TIMER2 alarm/overflow interrupt path works
(libkernel's own INTC_TIM2 handler), DelayThread/nanosleep/sleep/clock work, kernel alarms
(SetAlarm/iSetAlarm/ReleaseAlarm) and INTC VBLANK handlers work, GsPutIMR/GsGetIMR/SetGsCrt are
stored (nanosleep's init_scr now completes; its GIF DMA writes are still ignored, M2.3), and
`--frames N` stops cleanly. Because every ps2sdk program keeps libkernel's TIMER2 overflow
interrupt enabled, a program whose threads all wait no longer stops with 249: it idles forever,
as on hardware, and needs `--frames N` (deadlock 249 remains when nothing at all is scheduled).
graph, rewinddir and regress are untouched here (M2.3, M2.4).

**Coverage (translated, 2 rounds):** kthread 99.13% (fixed point in 2 rounds); upstream ee/muldiv
(hand-run, 2 rounds) 99.84% with stdout matching its .expected. The never-ending samples have no
coverage figure yet:
`recomp build`'s profile run has no frame limit (it must not cut a finite program short), so it
hits its 120 s cap, writes no trace, and the build keeps the round-1 static translation, which is
what the translated column above ran. Giving the profile run a `--frames` budget for such
programs is left to M2.5/M2.6.

## Status after M2.4 (2026-09-23)

M2.4 backed the FILEIO RPC server (0x80000001) with a host directory (`ps2/iop/fileio.h`; the
DECISIONS.md entry "host: fileio"). The runtime takes `--host-dir <dir>`. The default is
`<executable dir>/data` if that directory exists, otherwise the executable's own directory. The
runs used the same `recomp build` commands as M2.2 (`--rounds 1 --no-translate` for interp,
`--rounds 2` for translated). Each binary then ran from `/tmp` with
`--host-dir <fresh copy of tests/elf/bin/samples/host>`.

| name | interp | translated | ends how | stdout |
|---|---|---|---|---|
| regress | exit 0, 14/14 | exit 0, byte-identical (sha256 `b418dd2a...77eb`) | `--frames 700` (the tests, then one `sleep(10)`) | `Running 14 tests`, 14 × `SUCCESS: all checks passed`, `SUCCESS: all tests passed!`, `I am alive` |
| rewinddir | exit 0 | exit 0, byte-identical | `--frames 300` (init_scr + sleep(3), then SleepThread) | the listing below, twice |

Both builds still exit 1 after linking. These samples never exit, so the profile run reaches its
120 s cap (M2.2 note above). `tests/e2e/regress.cmake` accepts exactly that failure.

**regress, and why its output is right.** libcglue's cwd is `host:/` (argc = 0, so
`chdir("host:")`, which `__path_absolute` turns into `host:/`). Every test path therefore lands in
the host root:

- `testfiles/dummy` is the sample's own input, `hello world\n` (12 bytes). fopen, fgets, fread,
  fgetc and fseek/ftell (`SEEK_END` gives 12) read it back.
- `testfiles/dummy2` is created and removed by test 2. Test 5 (`w+`) then creates it again and
  leaves `hehello world` (13 bytes) behind.
- Test 8's stat prints `mode 100666, size 12` and `time Sat Jan  1 00:00:00 2000`. The mode is
  fixed at FIO_SO_IFREG|R|W, which libcglue maps to S_IFREG|0666. The timestamp is the HLE's
  fixed one; the GMT OSD timezone keeps mktime/ctime from shifting it.
- Test 9 prints `testfiles/ mode 40777, size 0`.
- Tests 10 and 11 create and remove `dummydir`.
- Test 13 lists `testfiles/` twice as `dummy`, `dummy2`. That is sorted order, with no `.`/`..`
  (the same answer as Play!'s host device).
- Test 14's missing file gives -ENOENT, which libcglue turns into -1.

These values match what the host directory holds after the run. No `FAILURE` line is printed.

**rewinddir, and why its output is right.** `getcwd` returns `host:/`, so `opendir` lists the host
root. With the sample's host directory as the root, that root holds only `testfiles/`:

```


Starting rewinddir TESTS...
testfiles -> Directory


Executing rewinddir function...
testfiles -> Directory


Test finished!
```

`d_type` comes from dread's FIO_SO_IFDIR. `rewinddir` works through `lseek(fd, 0, SEEK_SET)` →
libcglue's dclose + dopen, so the second pass lists the same snapshot again. With the default root
(the binary's directory, `x86_64-linux/`, whose only entry is the binary), both passes print
`rewinddir -> File`. `fileio_test` runs rewinddir.elf against a root holding `a_dir/`, `b.txt` and
`testfiles/`. The byte order it checks is `a_dir -> Directory`, `b.txt -> File`,
`testfiles -> Directory`.

**Unknown RPCs.** Both samples use only fileio functions 0-4 and 6-12. No fileXio/iomanX server
is bound. The only IOP log line is the pre-existing `iopheap load ... rom:ROMVER`.

**The other samples were rerun in interp mode with M2.4 and are unchanged.**

- timer_alarm: the same 12 lines.
- timer_alarm_stop: 4 lines.
- timer_alarm_sleep: 28 lines.
- systemTime: 46321 lines at `--frames 30`.
- nanosleep: 16 lines, ending in `nanosecond looks to works properly`.
- kthread: equal to kthread.expected.
- kintr: now prints `kintr: v0 w v3 rc B A D d` / `kintr: done`. This is M2.3's in-progress
  DMAC channel 9 work, not M2.4.

**Gates:**

- `e2e_samples_regress` (tests/e2e/regress.cmake, `--no-translate`) runs in make check.
- tests/unit/fileio_test.cpp covers path mapping and escape rejection, file I/O, sorted dread,
  the stat and dirent layouts, errno values, FILEIO over SIF, and regress/rewinddir run in-process.

## Status after M2.3 (2026-09-23)

M2.3 added the DMAC channels 0-4/8/9 with completion events, the GIF PATH3 parser into a GS
register file, GS SIGNAL/FINISH/LABEL + IMR + the GS interrupt, VIF1 registers, CPCOND0 (BC0x)
and ResetEE (DECISIONS #23). Runs: the M2.2 commands (`--rounds 1 --no-translate` interp,
`--rounds 2` translated, `<bin> --headless --frames N`), with the tool built from the working
tree, compared against the tool built from HEAD 242e352 (M2.2).

| name | before (M2.2) | after (M2.3), interp and translated |
|---|---|---|
| kintr | blocked in phase 3, no stdout; `unhandled mmio write 0x1000d480/d410/d420/d400` | exit 0 by itself; stdout **equal to kintr.expected** in both modes |
| graph | `unhandled mmio write 0x1000a040/a050/a080/a020/a010/a000`; spins forever in `draw_wait_finish` (FINISH never set) | reaches `--frames 120`; no MMIO or syscall log line besides the common ones and `SetGsCrt`; 21 vsync waits, 20 sprites, then SleepThread |
| nanosleep | `unhandled mmio write/read 0x1000a0x0` (init_scr's GIF DMA ignored) | no DMAC/GIF/GS log lines; same 16 lines of stdout (sha256 `b9d6bcd1...`), both modes |
| rewinddir | same GIF DMA lines before its own test | no DMAC/GIF/GS log lines (the rest of its output is M2.4) |
| kthread, timer_alarm, timer_alarm_stop, timer_alarm_sleep, systemTime | M2.2 outputs | unchanged: 133 B (= expected), 12, 4, 28 lines, systemTime 46321 lines at `--frames 30` (per-mode numbers as before) |

The remaining stderr of graph/nanosleep/rewinddir is the M2.2 common set (SetSyscall,
GetEntryAddress, `iopheap load ... rom:ROMVER`) plus `SetGsCrt (2) HLE: records ...`.

**graph, and why its run is right.** The sample (ps2sdk ee/graph/samples/graph.c) sends every
packet with `dma_channel_send_normal(DMA_CHANNEL_GIF, ...)`, waits with `draw_wait_finish`
(polls CSR.FINISH, then writes it back to clear) and `graph_wait_vsync` (CSR.VSINT), and before
reusing its one packet buffer spins in `dma_wait_fast` (BC0F on CPCOND0, with D_PCR.CPC2 set by
`dma_channel_fast_waits`). Each FINISH becomes visible at the completion cycle of the DMA that
carried it (16 + 2 * Q EE cycles after CHCR.STR). CIS2 stays set between transfers (no handler,
CIM2 clear), so CPCOND0 holds. `gif_test.cpp` runs graph.elf to `--frames 40`. After the 21
vsyncs and 20 sprites, the last XYZ2 in the GS register file is the 20th sprite's second corner,
`((19*20+100)+2048)<<4 = 0x9E00`, `((19*10+100)+2048)<<4 = 0x9220`. The guest then idles in
SleepThread until the 40th field. Nothing is drawn: the register file is M3's input.

**kintr** phase 3 is a toSPR (ch9) normal transfer of 4 qwords. Its completion at start + 24
cycles raises CIS9, and with CIM9 set (EnableDmac) the kernel runs the handler. That handler's
iSignalSema wakes main, which was blocked in WaitSema, so the idle loop advances the clock to the
completion. The scratchpad words match, so the log ends with `d`. The program then prints both
expected lines and returns.
