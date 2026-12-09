# Doom gate (M4.5, 2026-10-20)

PLAN M4.5: "Freedoom demo playback checksum == native Linux build (else SSIM >= 0.97 vs Play!),
interp and translated, Windows == Linux". This page has the checksum policy (DECISIONS #62), the
evidence it rests on, the gate runner and its results. The starting point is docs/doom-baseline.md:
doomdemo.elf plays DEMO1 to DGEND in both modes, the gametic sequence and DGEND equal native, and
25 of 2702 per-frame CRCs differ from native.

**Short answer.** recomp's DG lines are identical to Play!'s, an independent PS2 implementation,
on every one of the 2702 frames. The 25 frames that differ from native belong to the PS2 build
(its 32-bit memory layout), not to recomp. The gate compares exactly against both references:
against Play!'s DG lines on every frame, and against native on every frame except a committed list
of 25. Each listed frame is recorded with its class and its evidence. No frame has a tolerance.

## 1. Play! as the independent PS2 reference

The recomp-oracle image (`make oracle-image`, Play! `83700b2c...` with the four patches in
docs/oracle.md, nothing added) was built on this machine in about 3 min. doomdemo.elf runs as a
bare ELF with `--host-dir` holding a fresh copy of freedoom2.wad. Play!'s host device reads the
28 MB file without trouble.

    docker compose run --rm oracle sh tools/oracle/run.sh tests/elf/bin/doom/doomdemo.elf \
        --frames 8000 --out runs/m45b/play8000 --host-dir runs/m45b/host-play8000 --timeout 1800
    -> run.sh exit 0 after 110 s; 2702 DGFRAME lines;
       DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0

- **Play! == recomp, all lines.** The DG lines are byte-identical to recomp's interp and translated
  runs: 2703 lines (2702 DGFRAME + DGEND), every CRC and every gametic. They are committed as
  `tests/elf/doom/doomdemo.ps2.expected` (sha256 `a9cd8c9a...a4f3`).
- **Play! vs native.** They differ in exactly the same 25 CRCs as recomp: 161 207 606 1256 1393
  1402 1439 1444 1448 1450 1581 1582 1591 1613 1631 1653 1655 1658 1670 1807 1871 1885 2005 2111 2503.
- **The CRCs do not depend on emulator timing.** Play! spends its fields differently: by field 600
  it has drawn 254 frames, recomp 293 (Play!'s fileio RPC costs and idle heuristic, docs/oracle.md).
  Even so, the frames are the same, because the demo's clock is virtual (DECISIONS #60).
- A 600-field run and the 8000-field run agree on their common 254 lines, and the gate's own oracle
  step later reproduced the 8000-field result.
- Play! needs about 6400 fields to reach DGEND. The gate gives it 8000, which take about 107 s.

## 2. Native under ASLR: which frames are unstable

`ASLR_RUNS=30 tools/doom-native.sh run` (plus the gate's own 4 runs): every ASLR run differs from
the ASLR-off reference in **exactly 1256, 1807 and 2111** and in no other frame. These are the
frames of `doomdemo.addrdep`. The other 2699 frames were stable in all 34 ASLR runs and in both
ASLR-off runs.

## 3. Pixel-level evidence for the 25 frames

- **Native.** `tools/doom-native.sh dump <frames>`: `doomgeneric_headless.c` takes `DG_DUMP_DIR` /
  `DG_DUMP_FRAMES` and writes the 320x200 32-bit `DG_ScreenBuffer` of those frames as
  `dg_NNNN.raw`. That is the hashed buffer: each file's CRC-32 equals its DGFRAME crc, checked for
  all 25. It writes with open/write from static storage, so the engine's heap sees no allocation.
  The DG lines of a dumping run equal `doomdemo.expected`.
- **recomp.** The translated doomdemo binary ran with `--dump-dir` on every field (5417 PNGs,
  128 s). `tools/doom-gate.py pixels` turns each 640x448 picture back into the 320x200 buffer. The
  layer draws the texture as one nearest-filtered sprite (2x across, 2.24x down), so it samples
  each texel's centre row. It then matches the buffer's CRC to recomp's DGFRAME lines. All 25
  frames were found, so the displayed picture is exactly the hashed buffer. The dumping run's DG
  lines equal `doomdemo.ps2.expected`.
- **Metrics.** Differing pixels, their bounding box, and SSIM (tools/oracle/ssim.py) on the
  320x200 buffers.

| frame | class | shown at field | native crc | PS2 crc (recomp == Play!) | pixels | where | SSIM luma | SSIM rgb |
|---|---|---|---|---|---|---|---|---|
| 161 | ps2-layout | 338 | 8acfd4b3 | 40e63464 | 5 | x200-204, y157 | 0.999057 | 0.999177 |
| 207 | ps2-layout | 430 | b917ea0f | 14ba4c6b | 2 | x213-214, y111 | 0.999662 | 0.999709 |
| 606 | ps2-layout | 1228 | 82ea0ffe | adb004f2 | 1 | x198, y151 | 0.999988 | 0.999982 |
| 1256 | native-unstable | 2528 | da6bed5a | fd1b7aa8 | (4) | x282-285, y128 | (0.999668) | (0.999485) |
| 1393 | ps2-layout | 2802 | 596e9cd6 | 2d56b69e | 1 | x242, y36 | 0.999878 | 0.999817 |
| 1402 | ps2-layout | 2820 | ef89792d | 777d9443 | 1 | x28, y29 | 0.999949 | 0.999911 |
| 1439 | ps2-layout | 2894 | b16283be | 776ad854 | 1 | x174, y59 | 0.999916 | 0.999869 |
| 1444 | ps2-layout | 2904 | c2774a32 | 4a84c230 | 1 | x115, y53 | 0.999911 | 0.999866 |
| 1448 | ps2-layout | 2912 | b0f6fd32 | 2eff69b0 | 1 | x159, y56 | 0.999914 | 0.999876 |
| 1450 | ps2-layout | 2916 | 92afa19a | 45b7ac0e | 1 | x243, y57 | 0.999904 | 0.999851 |
| 1581 | ps2-layout | 3178 | 02d65738 | 67755cd4 | 1 | x254, y40 | 0.999977 | 0.999963 |
| 1582 | ps2-layout | 3180 | 73d828ca | e898c7e4 | 1 | x202, y73 | 0.999998 | 0.999998 |
| 1591 | ps2-layout | 3198 | fd42dd30 | 859f767e | 1 | x253, y45 | 0.999939 | 0.999900 |
| 1613 | ps2-layout | 3242 | eb5248e3 | 62385775 | 1 | x262, y39 | 0.999954 | 0.999926 |
| 1631 | ps2-layout | 3278 | 4695549d | d27738b2 | 1 | x149, y39 | 0.999938 | 0.999893 |
| 1653 | ps2-layout | 3322 | 81f5b85e | 5fdd9a3b | 1 | x253, y54 | 0.999994 | 0.999988 |
| 1655 | ps2-layout | 3326 | 45f9d32a | 42769379 | 1 | x128, y7 | 0.999917 | 0.999868 |
| 1658 | ps2-layout | 3332 | 6cd079d8 | f8b78dca | 1 | x152, y16 | 0.999913 | 0.999853 |
| 1670 | ps2-layout | 3356 | 2e13ace8 | 3fb620b4 | 1 | x300, y48 | 0.999918 | 0.999878 |
| 1807 | native-unstable | 3630 | f94c2b66 | 00ecec2b | (1) | x23, y86 | (0.999890) | (0.999828) |
| 1871 | ps2-layout | 3758 | 708bf8a1 | 6f362959 | 2 | x253-254, y127 | 0.999330 | 0.999376 |
| 1885 | ps2-layout | 3786 | f075cb82 | d66642f3 | 1 | x220, y107 | 0.999702 | 0.999696 |
| 2005 | ps2-layout | 4026 | 94c09b25 | 2722eabe | 1 | x125, y114 | 0.999998 | 0.999999 |
| 2111 | native-unstable | 4238 | eb0d3ce5 | 87ecc08a | (1) | x302, y99 | (0.999999) | (0.999971) |
| 2503 | ps2-layout | 5022 | c930e523 | c8fa7204 | 11 | x209-225, y156 | 0.998895 | 0.998646 |

Numbers in parentheses compare against one native run (the ASLR-off one) of a frame that varies
between native runs. They are shown only for completeness and decide nothing. Every difference is
a single pixel or a short run on one row, and the game state stays in lockstep. That is a column
or span fetch reading a byte or two past its data, which then depends on what lies there: a
32-bit PS2 heap on recomp and Play!, a 64-bit glibc heap natively. Lowest SSIM: 0.998895 luma and
0.998646 RGB (frame 2503), far above PLAN's 0.97. The gate does not use SSIM, because its
comparison is exact.

## 4. Policy (DECISIONS #62)

References:
- `tests/elf/doom/doomdemo.expected`: native, ASLR off.
- `tests/elf/doom/doomdemo.ps2.expected`: Play!.
- `tests/elf/doom/doomdemo.frames.tsv`: the 25 frames, each with its class, native CRC, PS2 CRC
  and evidence.

Classes:
- **native-unstable** (1256, 1807, 2111): compared with native on state (gametic) only, with no
  pixel figure.
- **ps2-layout** (the other 22): the native CRC is pinned in the table, and the PS2 CRC is
  compared exactly.

Gate rules, in tools/doom-gate.py:

| rule | requirement |
|---|---|
| P0 | the native build, rebuilt and re-run, == `doomdemo.expected` (2 ASLR-off runs). Every frame that varies in this run's 4 ASLR runs must already be a native-unstable row |
| P1 | interp and translated: every DG line == `doomdemo.ps2.expected` (all 2702 CRCs, gametics, DGEND) |
| P2 | DGEND and every gametic == native; every CRC == native except the 25 listed frames |
| P3 | the committed files agree with each other (the PS2 and native references differ exactly in the listed CRCs, with the recorded values; addrdep ⊆ native-unstable) |
| P4 | Play! re-run (or cached by ELF, WAD, run.sh, patch set and image id) == `doomdemo.ps2.expected` |
| P5 | interp == translated: stdout and final state hash; translated coverage >= 99 % |
| P6 | doom.elf smoke, both modes, 600 fields with `tests/elf/doom/doom-menu.pad` (Start at field 300): exit 0, no unknown-syscall / unhandled lines, no DGERROR; translated coverage >= 99 %; interp == translated stdout and pictures at fields 300/400/600; field 400 == the golden main-menu picture (`tests/golden/doom/doom-smoke.tsv`, checked by eye) |

**State hash across modes (P6, strict).** doom.elf reads the EE timer. Before the M4.5a fix
(DECISIONS #61) its interp and translated cycle totals differed (2625968230 vs 2625968382 over 600
fields), so the gate first reported this as an INFO row. Since 3069d9c both modes end in the same
final state, and the gate requires it by default; `--no-strict-state` (or `DOOM_STRICT_STATE=0`)
turns the check off for diagnosis only. The menu golden picture was re-checked after the fix and is
unchanged (d309c41294b8622c).

## 5. Running it

    tools/doom-fetch.sh                      # once: cache/doom/ (WAD, archive)
    make doom-elf                            # the Doom ELFs (never committed, DECISIONS #70)
    make oracle-image                        # once per machine (build slot)
    make check BUILD_DIR=build/t6 JOBS=8     # the recomp under test (build slot)
    BUILD_DIR=build/t6 tools/doom-gate.sh    # -> runs/doom-gate/summary.md, DOOM_GATE_OK / DOOM_GATE_FAIL

The first three lines are prerequisites, once per machine (`make doom-elf` again after a change
to tests/elf/doom/; without the ELFs `tools/doom-gate.sh` prints DOOM_GATE_SKIP, DECISIONS #70). `tools/doom-gate.sh` and
`tools/m4-gate.sh` check both before they start (the WAD and the pinned doomgeneric archive in
`cache/doom/`, the `recomp-oracle` image), and fail at once with these two commands if either is
missing (review N7, DECISIONS #68). `tools/m4-gate.sh --reuse-doom` and `--no-doom` do not need them.

`tools/doom-gate.sh` takes its slots itself: build slots for the native and recomp builds, one
title slot for all runs, one at a time. `DOOM_GATE_NOLOCK=1` turns that off. Options (each is
diagnosis only: the summary's `options:` line records it, and `tools/m4-gate.sh --reuse-doom`
accepts only a summary of `strict-state on, oracle run/cached, native re-run, build fresh` with
the P0 and P4 rows present and PASS; DECISIONS #68):
- `--no-native`: skip P0 (an INFO row).
- `--no-oracle`: skip P4 (an INFO row, nothing compared). The committed Play! reference still
  applies to P1.
- `--no-windows`: no Windows builds and no package.
- `--no-strict-state`: diagnosis only (see P6); a run with it is not the M4 gate.
- `--skip-build`: reuse `$BUILD_DIR/doom-gate/`.

The Windows package (`out/doom-win/`, `out/doom-win.zip`) carries the GPL-2 text
(`DOOM-LICENSE-GPL-2.txt`, = tests/elf/doom/LICENSE), `SOURCE.txt` (doomgeneric's URL, commit,
archive and tree sha256, the recomp commit) and the layer's own source and build files under
`source/` (review N6, DECISIONS #68).

The gate is not part of `make check`, because it needs the fetched WAD, the oracle image and about
50 min. Wall times, measured:

| step | time |
|---|---|
| native build + runs | ~2 min |
| recomp builds (translated profile loop) | doomdemo 410 s, doom 422 s |
| Windows builds | 460 s / 433 s |
| doomdemo interp run | 375 s |
| doomdemo translated run | 82 s |
| doom interp / translated (600 fields) | 38 s / 13 s |
| Play! (8000 fields) | 107 s |

The summary header records the recomp binary's sha256, git HEAD and dirty state (DECISIONS #51
B1), and the ELF and WAD hashes.

Pixel evidence, as measured above:

    NOBUILD=1 tools/doom-native.sh dump 161,207,...,2503        # out/doom-native/dump/dg_NNNN.raw
    # translated doomdemo with --dump-dir on every field (build container), then:
    python3 tools/doom-gate.py pixels <dump dir> out/doom-native/dump 161,207,...,2503 <recomp dg.txt> <out.tsv>

## 6. Windows

`tools/doom-gate.py winpkg`, run by the gate unless `--no-windows`, writes `out/doom-win/` and
`out/doom-win.zip`. The package holds:
- `doomdemo.exe` and `doom.exe`: the x86_64-windows translated builds from the gate's own `--out`,
  next to the Linux binaries it ran;
- `freedoom2.wad` with `FREEDOOM-COPYING.txt` and `FREEDOOM-CREDITS.txt` (BSD-3);
- `doom-menu.pad`;
- `expected/`: the Linux DG lines, the hash.json of the translated doomdemo and doom runs, and the
  doom stdout;
- `README.txt` and `SHA256SUMS`;
- `check.ps1`.

`powershell -ExecutionPolicy Bypass -File .\check.ps1` runs three checks and prints
`DOOM_WIN_OK` or `DOOM_WIN_FAIL`:
1. doomdemo.exe translated: DG lines == Linux, and hash.json byte-equal;
2. doomdemo.exe `--no-translate`: DG lines == Linux (about 6 min);
3. doom.exe with the pad script: stdout and hash.json == Linux, and field 400 is dumped.

## 7. Results

### On main after M4.5a (strict state on)

`BUILD_DIR=build tools/doom-gate.sh --strict-state` on 3069d9c plus this change's uncommitted gate
files (hence "dirty"); DOOM_GATE_OK. The M4.6 gate re-runs it on a clean checkout.

- recomp: `/work/build/linux-release/recomp` sha256 `751c4e3a2446824492bc1c4e890a8c23da8138f70dacec1af2ef00b0d6ba1c4b`
- checkout: commit `3069d9ca02254c25246553ded3d960363fec0039`, dirty: yes (13 paths)
- doomdemo.elf `7c94a242905db1fa`, doom.elf `17ba16135018e153`, freedoom2.wad `a8772e0888470325`
- options: strict-state on, oracle run/cached

- doomdemo interp: binary `ec1a848ccd6a1602`, final state `ce56892e73386b8365c14fcad8497e42cc1452ea985e539aa8d3bcc95a75c4c6`
- doomdemo translated: binary `62519f08511fd34e`, final state `ce56892e73386b8365c14fcad8497e42cc1452ea985e539aa8d3bcc95a75c4c6`

| check | result | detail |
|---|---|---|
| P3 committed references consistent | PASS | doomdemo.ps2.expected vs doomdemo.expected: 2702 frames, CRC differs exactly on the listed frames; frames.tsv: 3 native-unstable, 22 ps2-layout; addrdep [1256, 1807, 2111] all native-unstable |
| P0 native build == doomdemo.expected (ASLR off, 2 runs) | PASS | DOOM_NATIVE_OK |
| P0 native frames that vary under ASLR are native-unstable rows | PASS | this run's ASLR runs: [1256, 1807, 2111] |
| P4 Play! == PS2 reference | PASS | 2703 DG lines, identical |
| doomdemo interp exit | PASS | rc 0, 365.6 s |
| P1 doomdemo interp == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| P2 doomdemo interp DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| P2 doomdemo interp frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| P2 doomdemo interp CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| doomdemo translated exit | PASS | rc 0, 104.5 s |
| P1 doomdemo translated == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| P2 doomdemo translated DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| P2 doomdemo translated frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| P2 doomdemo translated CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| P5 doomdemo interp == translated | PASS | stdout identical: True; final state ce56892e73386b83 / ce56892e73386b83 |
| P5 doomdemo translated coverage >= 99% | PASS | 26651837908 / 26652316497 = 99.9982% |
| P6 doom interp boots and runs 600 fields | PASS | rc 0, 39.9 s |
| P6 doom translated boots and runs 600 fields | PASS | rc 0, 12.3 s |
| P6 doom translated coverage >= 99% | PASS | 99.9901% |
| P6 doom interp == translated (stdout, pictures 300,400,600) | PASS | stdout identical: True; pictures identical: True |
| P6 doom main menu open at field 400 (golden picture) | PASS | decoded-pixel sha256 d309c41294b8622c, golden d309c41294b8622c |
| P6 doom interp == translated final state (--strict-state) | PASS | 0641ec65140816cf / 0641ec65140816cf |

DOOM_GATE_OK

### Earlier: the M4.5b worktree (before M4.5a, strict state off)

Gate run on the M4.5b tree (worktree; see the summary for its commit and dirty state),
`BUILD_DIR=build/t6 tools/doom-gate.sh`:

- recomp: `/work/build/t6/linux-release/recomp` sha256 `68cbe3f82697babd8a979ed4361f74437f3c739c917faa2b7334810de34023ca`
- checkout: commit `92e363b930b204054c665ac314357bb8ede0ae98`, dirty: yes (1 paths)
- doomdemo.elf `7c94a242905db1fa`, doom.elf `17ba16135018e153`, freedoom2.wad `a8772e0888470325`
- options: strict-state off, oracle run/cached

- doomdemo interp: binary `0080fe6cd0927af7`, final state `ce56892e73386b8365c14fcad8497e42cc1452ea985e539aa8d3bcc95a75c4c6`
- doomdemo translated: binary `200da4991222feb6`, final state `ce56892e73386b8365c14fcad8497e42cc1452ea985e539aa8d3bcc95a75c4c6`

| check | result | detail |
|---|---|---|
| P3 committed references consistent | PASS | doomdemo.ps2.expected vs doomdemo.expected: 2702 frames, CRC differs exactly on the listed frames; frames.tsv: 3 native-unstable, 22 ps2-layout; addrdep [1256, 1807, 2111] all native-unstable |
| P0 native build == doomdemo.expected (ASLR off, 2 runs) | PASS | DOOM_NATIVE_OK |
| P0 native frames that vary under ASLR are native-unstable rows | PASS | this run's ASLR runs: [1256, 1807, 2111] |
| P4 Play! == PS2 reference | PASS | 2703 DG lines, identical |
| doomdemo interp exit | PASS | rc 0, 390.2 s |
| P1 doomdemo interp == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| P2 doomdemo interp DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| P2 doomdemo interp frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| P2 doomdemo interp CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| doomdemo translated exit | PASS | rc 0, 90.2 s |
| P1 doomdemo translated == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| P2 doomdemo translated DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| P2 doomdemo translated frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| P2 doomdemo translated CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| P5 doomdemo interp == translated | PASS | stdout identical: True; final state ce56892e73386b83 / ce56892e73386b83 |
| P5 doomdemo translated coverage >= 99% | PASS | 26651974060 / 26652316497 = 99.9987% |
| P6 doom interp boots and runs 600 fields | PASS | rc 0, 39.0 s |
| P6 doom translated boots and runs 600 fields | PASS | rc 0, 16.1 s |
| P6 doom translated coverage >= 99% | PASS | 99.9907% |
| P6 doom interp == translated (stdout, pictures 300,400,600) | PASS | stdout identical: True; pictures identical: True |
| P6 doom main menu open at field 400 (golden picture) | PASS | decoded-pixel sha256 d309c41294b8622c, golden d309c41294b8622c |
| P6 doom final state interp vs translated (not gated: --strict-state off, M4.5a timer drift) | INFO | 0641ec65140816cf / 9b220889667b2db4, cycles 2625968230 / 2625968382 |

DOOM_GATE_OK

Dirty: 1 path, the untracked worktree-local `compose.override.yaml`, which mounts the main
checkout's repository directory read-only so that version control works inside the containers. The
first run, on a cold `build/t6/doom-gate/`, gave the same results: recomp builds 410/422 s, Windows
builds 460/433 s, doomdemo interp 375 s, translated 82 s. Windows package: `out/doom-win/` and
`out/doom-win.zip` (rebuilt on each run; its README.txt and SHA256SUMS name the build). The Windows
results are pending: run `check.ps1` on the Windows PC.
