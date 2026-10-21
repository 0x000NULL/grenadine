# ps2sdk samples: determinism and expected outputs (M2.5, M2.6)

This file follows docs/samples-baseline.md (M2.1 baseline, M2.2-M2.4 status). It records the
M2.5 determinism work (the `--deterministic` state hash), the M2.6 samples runner and floor
gate, which `.expected` files were frozen and why each of their lines is right. The design
decisions are DECISIONS.md #26.

Regenerate:

    recomp verify --samples tests/elf/bin/samples --mode interp|translated|both --out <dir> [--runs 3] [--jobs 3]
    recomp verify --determinism <binary> [--runs 3] [--frames N] [--no-translate] [--host-dir <dir>]

`make check` runs interp mode as ctest `samples_gate`, which fails when the number of passing
samples drops below `tests/elf/bin/samples/FLOOR` (**19**, every sample; 10 until M4.1 added pad, padx and padscript, docs/pad-script.md; 13 until M4.2 added audtone, playwav and playwav2, DECISIONS #57; 16 until M4.3 added mctest, mctestold and mc_example, DECISIONS #58). Translated mode takes
far longer (a fixed-point profile loop per sample) and is run by hand for this report.

## 1. Determinism audit (M2.5)

Every source compiled into a game (runtime/, platforms/ps2/, the decoder TU) and the host
tool's code-generation path (src/) was searched for `time(`, `clock(`, `<chrono>`,
`gettimeofday`, `QueryPerformance*`, `GetTickCount`, `rand`/`random_device`/`mt19937`, `getenv`,
`sleep`, `directory_iterator`, `unordered_*`, `std::hash`, pointer casts, `%p`, `last_write_time`,
`localtime`/`gmtime`, `setlocale`, libm transcendental calls and `long` (LLP64); uninitialized
buffers that reach guest memory were read one by one.

| finding | where | verdict |
|---|---|---|
| no host clock, random source, `getenv`, locale or libm transcendental anywhere in the runtime or platform | runtime/, platforms/ps2/ | nothing to fix. Time is `Ctx::cycles` only (DECISIONS #20); no vsync pacing exists yet, so `--deterministic` has nothing to switch off |
| RTC | platforms/ps2 | not modelled at all (no libcdvd RPC server is bound), so nothing reads host time; pinned by absence. A future RTC must read a fixed value under `--deterministic` |
| `directory_iterator` in `dopen` | iop/fileio.cpp | already sorted by UTF-8 bytes (`std::string <`, which compares as unsigned char on every host) and filtered (DECISIONS #22). `rmdir` only tests emptiness |
| host file sizes, fixed stat times/modes | iop/fileio.cpp | deterministic given the host directory contents; the runner gives every run a fresh copy of the spec's host dir, because regress writes into it |
| default host root = the executable's directory | main_stub.cpp | a listing of that root names the binary (`rewinddir` vs `rewinddir.exe`), so it differs between Linux and Windows. Not changed (packaging depends on it); every determinism run passes an explicit `--host-dir` |
| `unordered_set` / `std::set` | ctx.cpp, mmio.cpp, sif.cpp, kernel.cpp | only "log once" de-duplication of stderr lines; never iterated, no guest-visible effect |
| structs copied into guest RAM | fileio `stat_to_bytes`/`dirent_to_bytes`, sif packets, kernel `ReferThreadStatus` words | every byte written explicitly (dirent is memset first; stat writes all 40 bytes); all kernel/IOP state structs have member initialisers |
| `std::hash` of the output path | src/cli (build directory name) | host-side file naming only |
| `long` | none in runtime/platform | nothing LLP64-sensitive |
| guest float | ps2float + `-ffp-contract=off -frounding-math` | unchanged; same gcc 13 code generation for both targets |

No fix to guest-visible behaviour was needed. What was missing was the means to prove it: the
state hash below, and a way to run never-ending programs to a fixed point in time (the profile
frame budget, section 4).

## 2. The hash

Defined in one place: platforms/ps2/include/ps2/state_hash.h serializes, little-endian:

1. `CTX1` + the architectural Ctx fields: gpr[32], hi, lo (128-bit each), pc, sa, cop0
   status/cause/epc/count_bias, fpr[32], fcr31, acc, cycles, vf[32], vacc, vi[32],
   cop0_regs[32], pccr, pcr0, pcr1, perf_sync, exit_code, exited. Left out: the ram/spr/trace
   pointers, pending_irq (reserved), handover and next_event (dispatch bookkeeping);
2. `RAM1` + EE RAM (32 MB); 3. `SPR1` + scratchpad (16 KB);
4. `GS01` + GS privileged bank 0 and 1 (CSR computed at `cycles`), general registers
   0x00-0x7F, the internal PACKED Q;
5. `VU01` + VU0 micro/data, VU1 micro/data; since then `GSM1` (GS local memory, M3.4), `PAD1`
   (the pad script's digest, M4.1), `AUD1` (audio periods, underruns and the digest of the
   output, M4.2) and `MC01` (each memory card's state and the digest of its folder tree, M4.3):
   ps2/state_hash.h is the authoritative list.

runtime/include/recomp/state_hash.h runs, at every VBLANK start (the first safe point at or after
it, before `--frames` applies and before an interrupt is delivered; an idle jump over several
fields records each of them with the state it observed) a 64-bit XXH64 over that stream plus the
stdout byte count and the XXH64 of stdout so far; at exit, SHA-256 of the state and of the
whole stdout. `--hash-out <path>` writes hash.json (one frame record per line, fixed key order,
lowercase hex, binary mode); `--deterministic` without it prints the two final SHA-256s to
stderr. Reading the state has no side effect: a run with and without the recorder ends in the
same state (tests/unit/state_hash_test.cpp).

**Which runs must agree.** Every run of one binary in one mode with the same options and host
directory contents: byte-identical hash.json. Interrupts land at different instructions in the
two modes (DECISIONS #20), so per-frame state and stdout timing are per mode; the only cross-mode
comparison is the final `stdout_sha256` of samples whose output does not depend on timing. The
file has no host-dependent content (no paths, pointers, time or locale), so a Linux and a
Windows build of the same title in the same mode must write identical files.

## 3. Results: 3 runs per sample, both modes

`recomp verify --samples tests/elf/bin/samples --mode interp` (2 min) and `--mode translated`
(85 min: the fixed-point loop, up to 5 rounds, per sample), tool built from this tree in
`build/t35`, 3 runs per sample, 3 in parallel. **Every sample: 3/3 runs exit 0 with
byte-identical hash.json, in both modes.** `samples: interp 10/10`, `samples: translated 10/10`.

| sample | frames | frame records | final state sha256, interp | final state sha256, translated | stdout B | final stdout sha256 (interp = translated?) | expected |
|---|---|---|---|---|---|---|---|
| graph | 120 | 120 | `ef4376ae5bd9` | `ef4376ae5bd9` | 0 | `e3b0c44298fc` (empty) = | - (prints nothing) |
| kintr | 600 (exits) | 4 | `9c5b9e630366` | `92193a10bb57` | 38 | `45f7d891b4a5` = | match (derived, M2.1) |
| kthread | 600 (exits) | 0 | `f141c1eefbd7` | `f141c1eefbd7` | 133 | `3efec7c5ad02` = | match (derived, M2.1) |
| nanosleep | 3600 | 3600 | `f57941b7724e` | `61e92fd67378` | 342 | `b9d6bcd1745d` = | not frozen (section 5) |
| regress | 700 | 700 | `4097b39a1aeb` | `4097b39a1aeb` | 961 | `b418dd2a9dce` = | **frozen**, match |
| rewinddir | 300 | 300 | `34f50f1aa82b` | `34f50f1aa82b` | 127 | `a863324ede8b` = | **frozen**, match |
| systemTime | 30 | 30 | `fb69515b03d4` | `3063118e6328` | 833760 | `be249db41332` / `6016bc1c70e0` (differ, as expected) | omitted (section 5) |
| timer_alarm | 300 | 300 | `18561a088d6f` | `bc7e2abd0239` | 158 | `a581be0e7f64` = | **frozen**, match |
| timer_alarm_sleep | 600 | 600 | `c98fddc77c5a` | `c98fddc77c5a` | 700 | `f25bd0d29268` = | **frozen**, match |
| timer_alarm_stop | 420 | 420 | `74d560071548` | `12b2669f1b28` | 60 | `41106ebb2153` = | **frozen**, match |

(12-hex prefixes; the full values are in `<out>/samples.json`.) Final state is equal across the
two modes for graph, kthread, regress, rewinddir and timer_alarm_sleep: programs that spend their
time idle or exit before interrupts matter end in the same machine state. Where the program
busy-waits while interrupts arrive (timer_alarm, timer_alarm_stop, kintr, nanosleep's init_scr, systemTime) the
interrupt lands at a different instruction per mode (DECISIONS #20) and the state differs, as the
hash definition allows; stdout still agrees everywhere except systemTime, which prints elapsed
clock ticks.

## 4. The runner, the specs and the profile frame budget (M2.6, M2.5)

`recomp verify --samples <dir>` (src/verify/samples.{h,cpp}) takes every `<name>.elf` with a
`<name>.run` spec. A spec holds runtime options only (`frames = N`, `host = <dir>`; any other key
is an error, tests/unit/samples_runner_test.cpp), like an `.expected` file is test metadata, not
recompiler configuration. The build is the autotests runner's (`autotests::build_elf`, now
shared); translated mode's profile runs get the spec's frames and a copy of its host dir. Then
`verify_determinism_hash` runs it 3 times, each with a fresh copy of the host dir and (M4.3) its
own fresh, empty memory card folder (`--mc-dir runN/memcard`; the profile runs of a translated
build get one per round under the build's `profile/`), and run 1's stdout is compared with
`<name>.expected` when it exists.

Frame budgets (each chosen so that no event the output depends on is near the stop):

| sample | frames | guest s | reason |
|---|---|---|---|
| timer_alarm | 300 | 5.005 | events at 1.414, 2, 2.828, 4, 4.242 s; nearest others 4.242 and 5.656 s (0.76 / 0.65 s margin). 600 (M2.2's proposal) cost 54 s per interp run and put 9.898/10.0 s events near 10.01 s |
| timer_alarm_stop | 420 | 7.007 | events at 2, 4, 5 s; the released alarm would have fired at 6 s; the next event is 10 s (M2.2's 600 = 10.01 s left 10 ms between the second 5 s alarm and the stop) |
| timer_alarm_sleep | 600 | 10.01 | ticks at 0.35 k s; k = 28 is 9.80 s, k = 29 is 10.15 s |
| nanosleep | 3600 | 60.06 | 3 + 55 s of sleeping, then SleepThread |
| regress | 700 | 11.68 | tests take milliseconds; "I am alive" at ~10 s, the next at ~20 s |
| rewinddir | 300 | 5.005 | sleep(3), then the listings, then SleepThread |
| systemTime | 30 | 0.50 | prints ~46000 lines; determinism only |
| graph | 120 | 2.0 | 21 vsyncs + 20 sprites, then SleepThread |
| kthread, kintr | 600 | - | exit by themselves; 600 is a guard |

**Profile frame budget.** `recomp build --profile-frames N` (default 600) and
`LoopOptions::profile_frames` pass `--frames N` to every profile run, so a never-ending program
stops cleanly with its trace. Before, those runs hit the 120 s wall-clock cap, wrote no trace,
kept the static round-1 translation and `recomp build` exited 1; tests/e2e/regress.cmake no longer
accepts that failure (its build now exits 0, and the test takes seconds instead of ~2.5 min).
Translated coverage now exists for every sample (post-loop, per round):

| sample | rounds | coverage per round |
|---|---|---|
| graph | 4, fixed point | 99.998% > 99.9996% > 99.9997% > 99.9997% |
| kintr | 2, fp | 98.99% > 99.00% |
| kthread | 2, fp | 99.12% > 99.13% |
| nanosleep | 2, fp | 99.83% > 99.83% |
| regress | 2, fp | 98.99% > 99.01% |
| rewinddir | 2, fp | 99.92% > 99.92% |
| systemTime | 2, fp | 99.43% > 99.43% |
| timer_alarm | 2, fp | 100.00% > 100.00% |
| timer_alarm_sleep | 2, fp | 98.95% > 98.95% |
| timer_alarm_stop | 2, fp | 100.00% > 100.00% |

As for the autotests (DECISIONS #18), the rest is SYSCALL instructions and the interrupt-return
trampoline, which run in the interpreter by design.

## 5. Expected files: which were frozen, and why every line is right

Derived from the sample sources in the reference clone `/work/build/ref/ps2sdk` (ps2sdk
`3304cd8`, AFL 2.0; byte-identical to what the ELFs were built from, docs/samples-baseline.md),
**written by hand from that derivation, then compared with the runs**: all five matched on the
first comparison (one scripting slip in writing regress's octal modes was mine, not the
runtime's). Facts that come from our HLE rather than from hardware are named as such.

### timer_alarm.expected (frames 300) — frozen

Source `ee/kernel/samples/timer_alarm/test_alarm.c`: `flag = flag2 = 2` initially, so the first
loop pass prints nothing and arms `SetTimerAlarm(Sec2TimerBusClock(2), usercb, &flag)` and
`SetTimerAlarm(MSec2TimerBusClock(1414), usercb, &flag2)`. The callback sets `*arg = 1`; the
loop prints and re-arms the alarm whose flag is set. So the 2 s alarm fires at 2, 4, 6... s and
the 1.414 s one at 1.414, 2.828, 4.242, 5.656... s (plus microseconds of loop latency per re-arm).
Within 5.005 s, in time order:

| line | time | text |
|---|---|---|
| 1 | 1.414 s | `Hello there, sqrt(2) second tick!` |
| 2 | 2.000 s | `Hello there, 2 second tick!` |
| 3 | 2.828 s | `Hello there, sqrt(2) second tick!` |
| 4 | 4.000 s | `Hello there, 2 second tick!` |
| 5 | 4.242 s | `Hello there, sqrt(2) second tick!` |

The next event (5.656 s) is 0.65 s after the stop.

### timer_alarm_stop.expected (frames 420) — frozen

Source `timer_alarm_stop/test_alarm_stop.c`: alarm1 = 2 s (flag), alarm2 = 5 s (flag2), both
re-armed from the loop like above. The callback sets its flag and, when it is alarm2's, calls
`iReleaseTimerAlarm(alarm1)` and sets `alarm1 = -1`.

| line | time | text | why |
|---|---|---|---|
| 1 | 2 s | `2s alarm triggered!` | alarm1 fires; re-armed for 4 s |
| 2 | 4 s | `2s alarm triggered!` | alarm1 fires; re-armed for 6 s |
| 3 | 5 s | `5s alarm triggered!` | alarm2 fires, its callback releases the alarm1 due at 6 s; `flag` stays 0, so alarm1 is never armed again; alarm2 re-armed for 10 s |

Nothing fires between 5 s and the stop at 7.007 s: the absence of a third "2s" line (due at 6 s)
is what shows the release worked.

### timer_alarm_sleep.expected (frames 600) — frozen

Source `timer_alarm_sleep/test_alarm_sleep.c`: `while (1) { DelayThread(350 * 1000);
printf("Hello there, 350ms tick!\n"); }`. `DelayThread` (ee/kernel/src/delaythread.c) creates a
semaphore, arms `SetTimerAlarm(TimerUSec2BusClock(0, 350000))` whose callback `iSignalSema`s it,
and waits. The k-th line is printed at 0.35 k s plus the accumulated microseconds of printf and
alarm setup: k = 1..28 lie before 10.01 s (28 is at 9.80 s), k = 29 would be 10.15 s. So 28
identical lines `Hello there, 350ms tick!`.

### regress.expected (frames 700, host = host) — frozen

Sources `ee/libcglue/samples/regress/{runner.c,testsuite.c,stdio_tests.c}`. `run_testsuite`
prints `Running %d tests\n` (14 tests are added), then per test `"\nTest %d: %s "` where every
test name ends in `\n` (so a line `Test i: <name>` followed by a line holding one space, which the
test's own output continues), then the test's output, then `"\n"`; at the end
`"\nSUCCESS: all tests passed!\n"` when none failed. Every passing test prints
`"\nSUCCESS: all checks passed\n"`. So each test is the block
`<empty>` / `Test i: <name>` / ` <test output...>` / `SUCCESS: all checks passed` / `<empty>`.
libcglue's cwd is `host:/` (argc = 0, docs/samples-baseline.md "Status after M2.4"), so every path
is in the copied host root, which holds `testfiles/dummy` = `hello world\n` (12 bytes; regress's
own Makefile `input` rule).

| test | output between `Test i: <name>` and `SUCCESS` | why it passes |
|---|---|---|
| 1 fopen, fclose | (none) | the file exists |
| 2 create, remove | (none) | `fopen("testfiles/dummy2","wt")` creates, `remove` deletes |
| 3 fgets | (none) | reads `hello world\n` |
| 4 fread | (none) | `hel`, `lo wor` (3 x 2), then `ld\n` (3 >= 2), then 0 at EOF |
| 5 fwrite | (none) | `w+` creates dummy2, writes `he`, reads it back, appends 11 bytes: `hehello world` (13) |
| 6 fgetc | (none) | `h`, then EOF within 512 reads |
| 7 fseek, ftell | (none) | offsets 0, 4, 4, and SEEK_END 12 |
| 8 stat file | `fn testfiles/dummy mode 100666, size 12` / ` time Sat Jan  1 00:00:00 2000` / `<empty>` | `printf("fn %s mode %lo, size %d\n time %s\n", ...)` with `ctime()` ending in `\n`. Mode: our host: device reports FIO_SO_IFREG\|IROTH\|IWOTH (0x16, DECISIONS #22), which libcglue's `io_to_posix_mode` (ps2sdkapi.c) maps to S_IFREG\|0444\|0222 = 0100666. Size 12 is the file. Time: **our HLE's fixed timestamp** 2000-01-01 00:00:00 (DECISIONS #22), turned into time_t by `io_to_posix_time` (mktime; OSD timezone GMT) and printed by ctime; that date was a Saturday |
| 9 stat dir | `fn testfiles/ mode 40777, size 0` / ` time Sat Jan  1 00:00:00 2000` / `<empty>` | directory mode 0x27 = FIO_SO_IFDIR\|R\|W\|X -> S_IFDIR\|0777 = 040777; size 0 and the timestamp are **our HLE's fixed values** |
| 10 mkdir | (none) | creates `dummydir/` |
| 11 rmdir | (none) | removes it |
| 12 opendir, closedir | (none) | |
| 13 readdir, rewinddir | `entry[0] = dummy` / `entry[1] = dummy2` / `entry[0] = dummy` / `entry[1] = dummy2` | `testfiles/` now holds dummy and dummy2 (left by test 5); our dread lists them sorted, with no `.`/`..` (**our host: device's rule**, DECISIONS #22, same as Play!); rewinddir lists the same again; i == j == 2 |
| 14 failed open | (none) | `open("testfiles/invalidtextfile")` = -1 |

Then `SUCCESS: all tests passed!`, then the main loop's `sleep(10); printf("I am alive\n")` once
(at ~10 s; the next would be at ~20 s, after the 11.68 s stop). The test-8/9/13 lines depend on
the host: device's documented deterministic semantics; on hardware with ps2client they would
show the PC's modes, times and directory order.

### rewinddir.expected (frames 300, host = host) — frozen

Source `ee/libcglue/samples/rewinddir/main.c` (built with SCREEN_DEBUG = 1: `custom_printf` is
printf + scr_printf; only printf reaches stdout). After `init_scr(); sleep(3);`:
`"\n\nStarting rewinddir TESTS...\n"` (two empty lines, then the title); `getcwd` = `host:/`;
`opendir` of it lists the host root, which holds only `testfiles/` (a directory:
`d_type = DT_DIR` from FIO_SO_IFDIR, ps2sdkapi.c), so `testfiles -> Directory`; then
`"\n\nExecuting rewinddir function...\n"`, `rewinddir` (libcglue: dclose + dopen) and the same
single entry again; then `"\n\nTest finished!\n"`, SleepThread. 11 lines. The listing depends on
the fixture directory and the host: device's rules (no `.`/`..`), as for regress.

### Not frozen

- **nanosleep.** Every line but one is derivable: the title, `Waiting 1..10 second...`,
  `Checking if we have waited 55 seconds...` and `nanosecond looks to works properly`. The
  exception is `We have waited: 55002 milliseconds`: it is `(clock() - start) / 1000` (clock in
  µs via `_times`, TIMER2 at BUSCLK/256) around 55 s of nanosleep **plus the time the ten
  printf + scr_printf calls take**. Those 2 ms are our per-instruction cycle estimates for
  scr_printf's rendering, not something the source fixes (on hardware it is a different small
  number; the sample itself only requires < 5 ms). Byte-exact freezing would enshrine a model
  artefact, so the gate is determinism only. (Same bytes in both modes, sha256 `b9d6bcd1...`.)
- **systemTime.** Prints `Diff: N clocks` forever; N is the TIMER2 time of one printf, i.e. the
  cycle cost of printf, which differs between modes. A property check ("first diff 0, all
  multiples of 256") is not something the byte-exact runner does, so no .expected; determinism
  only.
- **graph.** Prints nothing. Its drawing state is in the hashed GS register file; determinism
  only.
- kthread and kintr keep their M2.1 derived expecteds (docs/samples-baseline.md), unchanged.

### Audio (M4.2, DECISIONS #57)

- **audtone.expected** (own program, frames 4500 as a guard; it exits after 68 s): derived from
  tests/elf/ee/audtone.c: the module loads, `audsrv_init 0`, `set_volume 0` (the EE library sends
  vol_values[25] = 0x3FFF for MAX_VOLUME, and the IOP's audsrv.c accepts 0..0x3FFF, its spu.h
  MAX_VOLUME; DECISIONS #64 corrects #57's "rejects anything above 100"), and per segment the
  byte/chunk totals the loop's arithmetic gives (48000 x 32 x 4 / 2048 = 3000 chunks; 22050 x 32
  frames of 2 bytes in 1024-frame chunks = 690 chunks, 1413120 bytes; `set_volume(50) 0`, then
  48000 x 4 x 4 / 2048 = 375 chunks, 768000 bytes).
- **playwav.expected / playwav2.expected** (ps2sdk rpc/audsrv samples, host = host-audio): frozen
  from the first interp run after checking every line against the source: the module ids are the
  HLE's (32 = LIBSD, 33 = audsrv, the first two loads), `set format returned 0`, "No error"; the
  4 s song_22k.wav (352844 bytes, the samples skip 0x30) gives 172 whole 2048-byte chunks: 21 dots
  (every 8th chunk) in playwav, 21 `\r<16384 k> bytes sent..` in playwav2, then the partial
  chunk, `sample: stopping audsrv`, `sample: ended`.
- Every run of these three also dumps its audio (`audio = wav`); tests/e2e/audio.cmake checks the
  dumps (non-silent, identical across runs and modes, no underrun) and their content
  (tools/wav-check.py, DECISIONS #64): playwav / playwav2 are exactly the zero-order-hold
  upsample of song_22k.wav from byte 0x30, audtone's last 4 s its first 4 s at 0x0BC2 / 0x3FFF.

### Memory card (M4.3, DECISIONS #58)

- **mctest.expected / mctestold.expected** (own program tests/elf/ee/mctest.c, XMCSERV / old
  MCSERV, frames 600 as a guard; both exit before the first VBLANK, so the hash has 0 frame
  records and only the final state). M4.6d (DECISIONS #65) re-derived the lines below from the
  ps2sdk mcman/mcserv/libmc sources by tracing the program (the derivation of each changed line is
  in #65); originally frozen from the first interp run after a line-by-line check: the first
  mcGetInfo of card 0 answers -1 then 0, port 1 -11 (empty); free 8000 on an empty card
  (8001 allocatable clusters, the root's first one used), 7989 after mkdir + 5000/964/100-byte
  files (root 2 clusters, the directory's 5 entries 3, data 5 + 1 + 1), 7990 at the end (the
  deleted delete.me keeps its directory slot; mcGetEntSpace 2); -2 (format 0) for the first
  probe after mcUnformat; listings in slot (creation) order; new files
  list as 0x8497 once closed, directories 0x8427, icon.sys 0x8015 while write-protected (open for
  writing -5); every time is the fixed RTC instant 2000-01-01 00:00:00 except the one set with
  mcSetFileInfo; -4 / -6 / -5 / -7 / -1 where the source says; the mc0: device lists "." and ".."
  with SCE_STM modes (0x17 files, 0x27 directories; a directory's size is its entry count). The
  two programs differ in exactly two lines: the banner and mcGetEntSpace, which libmc refuses (-1)
  without XMCSERV.
- **mctest_run2.expected**: mctest's second run on the same card folder (tests/e2e/memcard.cmake
  only; the runner gives every run a fresh card): free 7991 at the start (the folder keeps no
  deleted slot: mcman would answer 7990, the documented deviation of DECISIONS #65) and "previous
  save: 5000 bytes, OK", otherwise identical (the program unformats and formats before writing
  again).
- **mc_example.expected** (ps2sdk rpc/memorycard, unmodified, host = host-mc): frozen from the
  first interp run after checking every line against the source: -1 / 0 and type 2, free 8000,
  format 1 for mc0, -11 and zeros for mc1, an empty root listing, then "No previous save
  exists" and the two files written through fileio's mc0: device (icon.sys from its mcIcon, 964
  bytes; ps2dev.icn = our 1200-byte placeholder from host:).

## 6. Windows vs Linux

Per-host bytes are identical by construction (section 2). For the host check, kthread was built
with `recomp build tests/elf/bin/samples/kthread.elf --platform ps2 --target x86_64-windows --out
out --dist dist` (fixed point in 2 rounds, 99.13%); the .exe is cross-linked from the same
converged inventory as the Linux profile binary. Linux reference, translated mode:

    out/kthread/x86_64-linux/kthread --headless --deterministic --hash-out out/kthread/linux.hash.json --host-dir out/kthread/empty-host

gives `out/kthread/linux.hash.json` (sha256 of the file `d9beae82...69f5`; final state
`f141c1ee...e6ee`, stdout `3efec7c5...e13b`, 0 frame records: kthread exits after 44098 cycles).
The same flags on `out/kthread/x86_64-windows/kthread.exe` (or
`dist/x86_64-windows/kthread/kthread.exe`) must write a byte-identical file.

## Independent review (M2 gate, 2026-09-23)

A separate read-only review re-derived every frozen expected from source (ps2sdk 3304cd8 samples +
libkernel/libcglue; tests/elf/ee/*.c for kthread/kintr), generated the bytes and compared with `cmp`:

| file | verdict | notes |
|---|---|---|
| timer_alarm.expected | CONFIRMED | closest event to the 300-field stop: 651 ms after it |
| timer_alarm_stop.expected | CONFIRMED | closest: the released 6 s alarm, 1007 ms before the stop |
| timer_alarm_sleep.expected | CONFIRMED | closest: tick 29, 140 ms after the stop (tick 28 would need ~7.5 ms/iter extra delay to slip) |
| regress.expected | CONFIRMED-WITH-CAVEAT | lines 39, 40, 47, 48, 70-73 rest on recomp's host: conventions (DECISIONS #22), not PS2 behaviour; test 8's date round trip depends on DST off (zeroed osd_config2), not on the timezone |
| rewinddir.expected | CONFIRMED-WITH-CAVEAT | lines 4 and 8 rest on the host fixture + #22 conventions; cwd is `host:` (cwd.c:242), not `host:/` |
| kthread.expected | CONFIRMED | 30 tokens from strict-priority scheduling |
| kintr.expected | CONFIRMED | hardware-only caveat: ps2sdk's alarm patch InsertAlarm compares an absolute target with a duration, so "B before A" also needs TIMER3 < 100 at SetAlarm(B) on real hardware; recomp's HLE sorts correctly |

All 42 recorded runs (7 files x interp/translated x 3) match. Process note from the review: file
mtimes cannot prove the expecteds were written before the runs they were compared with; the
independent derivation makes that moot.

Cross-host determinism: timer_alarm built for Windows, run natively on the Windows 11 host with
`--frames 300 --hash-out`, gives a hash.json byte-identical to the Linux build's (300 frame records,
sha256 c80f0a6dcb56a7f182763f37d73b32c37f88dfc4d777b7ce78ffcbfb2f7c1256), and its stdout equals
timer_alarm.expected. kthread likewise (final record only; d9beae82...).

