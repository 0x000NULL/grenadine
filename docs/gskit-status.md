# gsKit SSIM gate: runner and status (M3.6b)

The M3 gate (STATUS.md "Milestone: M3", PLAN.md stage 7c): every one of the 20 gsKit examples
(docs/gskit-baseline.md) renders with luma SSIM >= 0.97 against Play! on every frame of 120,
recomp frame N against Play! frame N+offset, offset = the onset difference (docs/oracle.md
"Frame alignment", "Onset alignment"; "SSIM"). Gate scope:
DECISIONS #33 (fontm and pixelperfect are compared as rendered; a hires example whose Play!
reference is unusable gets a recorded per-example decision).

## Running the gate

From the repo root on the host (Git Bash). It needs the `recomp-build` and `recomp-oracle`
images and a release build of recomp in the `recomp-build` volume:

    tools/gskit-gate.sh [--translated] [--jobs N] [--timeout S] [--stride K] [NAME...]

- `NAME...` defaults to all 20 examples.
- `RECOMP=/work/build/<dir>/linux-release/recomp` (a path inside the container, default
  `/work/build/linux-release/recomp`) picks the recomp binary; `GATE_BUILD` the `--out` dir of
  the example builds (default `/work/build/gskit-gate/<mode>`, on the build volume).
- `--jobs N` (default 2): examples built and run at once, and SSIM processes (capped at 3).
- `--timeout S` (default 600): per example, for the recomp build, the recomp run and the Play! boot.
- `--stride K`: compare every K-th frame only. For a quick look; the summary then says it is
  not a gate result. The gate uses all 120.
- `--translated`: build with the normal profile loop (`--profile-frames 120`) and run without
  `--no-translate` (M3.6c). vsync's profile rounds take ~36 s, inside the 120 s cap.
- `RECOMP_JOBS=N` (env): `recomp build --jobs N` for the example builds (default 3). A cold
  translated build compiles 500-2300 emitted TUs: 8-50 min per example at `RECOMP_JOBS=2`, so give
  `--timeout` room (or re-run: ninja keeps finished objects); warm rebuilds take 20-40 s.

`tools/gskit-gate.sh` runs three steps of `tools/gskit-gate.py`, each in its container:

1. **recomp** (build container). Every build gets `--host-dir <fresh copy>` (M3.5c: passed to
   every profile run). Interp mode builds with `--rounds 1 --no-translate --profile-frames 1`: no
   translation follows from that profile run, and one frame keeps vsync far from the profile run's
   120 s cap (vsync's interp build takes 8.6 s). Then it runs the binary
   `--headless --no-translate --frames 125 --deterministic --host-dir <fresh copy of
   tests/elf/bin/gskit/host/<name>> --dump-dir runs/gskit-gate/<mode>/<name>/recomp`, cwd = the
   copy (the pattern of runs/m35b-verify/gskit.sh). Logs: `build.log`, `stdout.txt`,
   `stderr.txt`, `recomp.tsv` (exit codes, seconds, frames dumped) next to the frames.
2. **oracle** (oracle container). `tools/oracle/run.sh <elf> --frames 126 --all-frames
   --host-dir <fresh copy>` into `runs/gskit-gate/oracle/<name>/`. That directory is a cache: its
   `KEY` file holds the ELF sha256, a hash over the host dir's files (relative path + sha256), a
   sha256 over the Play! patch set (`docker/oracle.Dockerfile` + `docker/oracle/*`) and the frame
   count. A matching KEY skips the boot; KEY is only written after run.sh exits 0.
3. **compare** (build container). Offset = Play!'s first non-flat frame minus recomp's, if in
   [-3, +5], else +1 (DECISIONS #36; column `offset`). If neither side has a non-flat frame, the first
   frame whose flat colour differs from frame 1 counts as the onset (DECISIONS #43). For 120 frames N from the first recomp frame
   whose partner exists: `ssim.py`'s luma SSIM of recomp `frame_N.png` vs Play!
   `frame_{N+offset}.png`, after the example's region from
   `tools/gskit-gate.tsv`. Each distinct (recomp file, Play! file) pair is computed once (static
   scenes repeat frames; both PNG writers are deterministic) and identical pixels give exactly
   1.0 without the window loop. Output: `runs/gskit-gate/<mode>/<name>/ssim.tsv` (per frame) and
   `runs/gskit-gate/<mode>/summary.tsv` + `summary.md`.

Result per example: PASS (all 120 frames compared, min >= 0.97), FAIL (min below 0.97, or fewer
than 120 frames compared because the recomp run stopped early or a frame's size differs from
Play!'s; a run whose program returned from main with exit 0 before `--frames`, with Play!'s stdout
as long as recomp's, is compared only up to that frame, DECISIONS #37), BUILD_FAIL, NO_ORACLE (Play! run failed), SKIP (excluded by the decision table). The
step exits 1 unless every example passes. "frames_drawn" is the number of frames the recomp run
dumped, i.e. VBLANKs reached; a guest that spins without drawing still reaches all 120, and that
shows up as low SSIM, not as missing frames. "below" counts frames under 0.97. The note
"every compared Play! frame is one flat colour" marks a pass that proves nothing.

### Gate decisions: `tools/gskit-gate.tsv`

Tab-separated `name  region  decision`. `region` is `x,y,w,h` (cut from both 640x448 frames before
SSIM) or `skip`; `decision` must name the DECISIONS.md entry. Rows: vsync 160,160,320,128 (DECISIONS #40).

Optional columns `reference` and `first` (DECISIONS #42): `play` (default), `analytic:<name>` (a picture
computed in the gate from the example's own data, python stdlib; the best of several candidates) or
`golden` (tests/golden/gskit/<name>.sha256, the hash of each frame of the window; written from the run
when missing, and that run FAILs until reviewed and committed); `first` is the first recomp frame of the
120-frame window. Such an example is not run under Play! (the oracle step skips it) and has no offset.
Used for the four hires examples Play! cannot show: modetesthires, fhdbg, hires (left strip) and coverflow.

Optional column `settle` K (DECISIONS #44): the first K recomp frames of each video mode (frame 1 and every
frame whose canvas size differs from the one before) are compared and listed in ssim.tsv but not gated. vsync
uses 2 (its second field after each gsKit_init_screen scans a buffer redrawn all field long, a tear on hardware).

### Cost (this host)

| step | basic + cube + clut | all 20 |
|---|---|---|
| recomp build + run, 120 frames each | ~11 s per example | 2-14 s each, vsync 600 s timeout |
| Play! v2 boot to 121 + PNG conversion | 6.0 s per example; 0 when cached | 7-91 s each |
| SSIM | 360 pairs (355 distinct): 70.6 s at 2 processes, 51-59 s at 3 | 2165 pairs (1024 distinct): 169 s at 3 |
| wall, cold oracle cache / warm | 2 min 40 s / 1 min 18 s-1 min 28 s (`--jobs 3`) | |

## `make check`: e2e_gskit_frames

The gate needs the oracle image, so `make check` carries a cheaper regression test instead:
ctest `e2e_gskit_frames` (tests/e2e/gskit_frames.cmake). It builds basic, cube and clut (no host
assets) interp-only, runs each twice (six runs, three at a time) to `--frames 120 --deterministic
--dump-dir`, and requires every frame 1..120 to be byte-identical between the two runs and to the
sha256 in `tests/golden/gskit/frames.sha256` (360 lines). It took 35-41 s here at ccf21a2 and 40-70 s at e5a09b2 with the VM busy with
other projects' containers; the hashes did not change with M3.5c. Any change
that moves a pixel of those three fails it, and the GS timing work (M3.5c) may well do that on
purpose. For an intended change: re-run the gate on them (`tools/gskit-gate.sh basic cube clut`),
then regenerate the golden file:

    cmake -DRECOMP=<recomp> -DROOT=<checkout> -DOUT=<dir> -DUPDATE=ON -P tests/e2e/gskit_frames.cmake

## Results

**Translated: 20/20 pass** (M3.6c, 2026-10-14; HEAD c77b502 + DECISIONS #45, the BC0x translation;
recomp /work/build/t53/linux-release, `RECOMP_JOBS=2`, `--jobs 1`, Play! cache unchanged; compare 2392
pairs, 1360 distinct, 392.7 s at 1 process). The SSIM figures of the 16 Play!-referenced examples equal
the interp figures below (same pictures); coverflow's frames match its golden hashes, written from interp.
Coverage = build.json `coverage` (share of executed cycles in translated code at the fixed point; M1/M2
standard >= 95%). Before #45 coverflow sat at 50.16%, hires 95.68%, alpha 98.64%, basic 98.97%, fb
98.13% (libdma's BC0x DMA-wait loop ran interpreted).

| name | result | offset | compared | below | min | mean | coverage | functions | note |
|---|---|---|---|---|---|---|---|---|---|
| alpha | PASS | +1 | 120 | 0 | 0.997874 | 0.998074 | 100.00% | 2278 | |
| atlas | PASS | +3 | 120 | 0 | 0.999976 | 0.999978 | 100.00% | 1082 | |
| basic | PASS | +1 | 120 | 0 | 0.991769 | 0.994969 | 100.00% | 479 | |
| bigtex | PASS | +0 | 120 | 0 | 0.998606 | 0.999957 | 100.00% | 498 | |
| clut | PASS | +1 | 120 | 0 | 0.999879 | 0.999915 | 100.00% | 479 | |
| clutcsm | PASS | +1 | 120 | 0 | 0.999990 | 0.999990 | 100.00% | 484 | |
| coverflow | PASS | +0 | 120 | 0 | 1.000000 | 1.000000 | 99.53% | 514 | golden reference (the interp-written hashes match) |
| cube | PASS | +1 | 120 | 0 | 0.999986 | 0.999998 | 100.00% | 488 | |
| fb | PASS | +2 | 120 | 0 | 0.999925 | 0.999943 | 100.00% | 501 | |
| fhdbg | PASS | +0 | 120 | 0 | 0.996792 | 0.996923 | 99.98% | 2289 | analytic reference |
| font | PASS | +1 | 120 | 0 | 0.999902 | 0.999905 | 100.00% | 1092 | |
| fontm | PASS | +1 | 120 | 0 | 0.998634 | 0.998858 | 100.00% | 512 | |
| hires | PASS | +0 | 120 | 0 | 0.987955 | 0.997177 | 99.96% | 2300 | analytic reference, region 0,0,150,448 |
| modetest | PASS | -2 | 120 | 0 | 0.999869 | 0.999872 | 100.00% | 495 | |
| modetesthires | PASS | +0 | 120 | 0 | 0.999361 | 0.999361 | 99.63% | 500 | analytic reference |
| pixelperfect | PASS | +3 | 120 | 0 | 1.000000 | 1.000000 | 100.00% | 1096 | flat colours only (#43) |
| png-texture | PASS | +3 | 120 | 0 | 0.999955 | 0.999968 | 100.00% | 1079 | |
| texstream | PASS | +3 | 120 | 0 | 0.999979 | 0.999980 | 100.00% | 1081 | |
| textures | PASS | +2 | 120 | 0 | 0.999983 | 0.999983 | 100.00% | 2286 | |
| vsync | PASS | +1 | 108 | 0 | 0.999990 | 0.999990 | 100.00% | 484 | exits at frame 112; settle frames 1,2,52,53 (#44) |

All 20 at a fixed point after one round from the converged inventory (rounds=1); cold they took 2-3.

### Cross-host: Windows native == Linux (M3.6c)

`pwsh tools\gskit-cross.ps1 -Mode interp|translated [-Names a,b] [-SkipBuild] [-Recomp <path in
container>] [-GateBuild <gate --out dir>]` (DECISIONS #46): builds each example for x86_64-windows in
the build container (tools/gskit-cross.sh, the gate's flags and `--out` dir), runs that build's Linux
binary there and the .exe natively on this Windows 11 host, both `--headless --frames 120
--deterministic --hash-out --dump-dir` on a fresh copy of the host dir; pass = both exit 0,
hash.json byte-identical, every frame PNG's sha256 identical. Output: `out\gskit-cross\<mode>\`
(`summary.md`, per example linux/win hash.json and frame sha256 lists).

**interp 20/20 same, translated 6/6 same** (2026-10-14, same build as above).

| name | interp hash.json sha256 | interp frames | translated hash.json sha256 | translated frames |
|---|---|---|---|---|
| alpha | 0b0edb0fa2a7c824... | 120/120 | | |
| atlas | 29bac79dfe7a64b1... | 120/120 | | |
| basic | f23d28460d5abff0... | 120/120 | 3c35cbcc5e4b7bdf... | 120/120 |
| bigtex | 40d4e2f3859a95f5... | 120/120 | | |
| clut | 4cced58fe15573fc... | 120/120 | ea2dd619c56b51c7... | 120/120 |
| clutcsm | 8a8aab8e6d43f7fe... | 120/120 | | |
| coverflow | ad06c833c76b2534... | 120/120 | | |
| cube | e1750479a4a0911f... | 120/120 | 410ce11578f1ceae... | 120/120 |
| fb | 4fc2973bba5c2958... | 120/120 | | |
| fhdbg | 9209c8f1002f5095... | 120/120 | | |
| font | 7113d4d8f2f7c137... | 120/120 | | |
| fontm | 40e566d55dec86ce... | 120/120 | | |
| hires | 7b8d7edd59831408... | 120/120 | d49190169b532235... | 120/120 |
| modetest | e35ee2e73f523de1... | 120/120 | | |
| modetesthires | 29c9d4ddd9cfa355... | 120/120 | | |
| pixelperfect | 54e7ccb824c76dc1... | 120/120 | | |
| png-texture | 6b49a10e43c406b2... | 120/120 | 4bf148af89f278d5... | 120/120 |
| texstream | 4dd284d38cdecb30... | 120/120 | | |
| textures | b8fbf730996e3d1d... | 120/120 | | |
| vsync | cab0f9abe96d2a95... | 112/112 | 339331a8f7afae1d... | 112/112 |

Every row: Linux and Windows hash.json identical (the sha256 shown is of the file, same on both),
all frame PNGs identical, both exit 0. vsync exits from main at frame 112 on both. Not run translated:
the other 14 (a cold mingw compile of the emitted code is 8-50 min per example here).

**Interp: 20/20 pass** (HEAD 6b0af6b + DECISIONS #43, #44; build /work/build/t52, 2026-10-13,
Play! cache unchanged; compare 2392 pairs, 1360 distinct, 414.6 s at 1 process). Changes against the
table below: pixelperfect PASS (offset +3 from the first colour change, min 1.0, vacuous: the example
draws only the white clear on hardware too, #43); vsync PASS (frames 1, 2, 52, 53 not gated, min
0.999990, #44); coverflow, fhdbg, hires, modetesthires PASS against their own references (#41, #42).
The table below is the earlier 15/20 run, kept for its numbers.

Interp mode on HEAD **85d5d11** + the M3.6 integration (working tree: oracle patches 3-4,
onset alignment, early exit, display-rect HD, SignalSema stack zeroing; build /work/build/t50),
2026-10-13, Play! image `recomp-oracle` (Play! 83700b2 + four patches, core 104b049c...). Copy of
`runs/gskit-gate/interp/summary.md` after the vsync region (DECISIONS #40). "below" = frames
under 0.97.

| name | result | offset | frames_drawn | compared | below | min | mean | worst_frame | build | run | note |
|---|---|---|---|---|---|---|---|---|---|---|---|
| alpha | PASS | +1 | 125 | 120 | 0 | 0.997874 | 0.998074 | 28 | 0 | 0 |  |
| atlas | PASS | +3 | 125 | 120 | 0 | 0.999976 | 0.999978 | 60 | 0 | 0 |  |
| basic | PASS | +1 | 125 | 120 | 0 | 0.991769 | 0.994969 | 23 | 0 | 0 |  |
| bigtex | PASS | +0 | 125 | 120 | 0 | 0.998606 | 0.999957 | 32 | 0 | 0 |  |
| clut | PASS | +1 | 125 | 120 | 0 | 0.999879 | 0.999915 | 85 | 0 | 0 |  |
| clutcsm | PASS | +1 | 125 | 120 | 0 | 0.999990 | 0.999990 | 3 | 0 | 0 |  |
| coverflow | FAIL | +1 | 125 | 120 | 117 | 0.301788 | 0.325118 | 14 | 0 | 0 | onset recomp 4 / Play! -: offset +1; every compared Play! frame is one flat colour |
| cube | PASS | +1 | 125 | 120 | 0 | 0.999986 | 0.999998 | 15 | 0 | 0 |  |
| fb | PASS | +2 | 125 | 120 | 0 | 0.999925 | 0.999943 | 81 | 0 | 0 |  |
| fhdbg | PASS | +1 | 125 | 120 | 0 | 1.000000 | 1.000000 | 1 | 0 | 0 | onset recomp - / Play! -: offset +1; every compared Play! frame is one flat colour |
| font | PASS | +1 | 125 | 120 | 0 | 0.999902 | 0.999905 | 4 | 0 | 0 |  |
| fontm | PASS | +1 | 125 | 120 | 0 | 0.998634 | 0.998858 | 106 | 0 | 0 |  |
| hires | FAIL | +1 | 125 | 120 | 59 | 0.272249 | 0.664068 | 100 | 0 | 0 | onset offset +40 outside [-3, +5]: offset +1 |
| modetest | PASS | -2 | 125 | 120 | 0 | 0.999869 | 0.999872 | 6 | 0 | 0 |  |
| modetesthires | FAIL | +1 | 125 | 120 | 115 | 0.345031 | 0.372321 | 6 | 0 | 0 | onset recomp 6 / Play! -: offset +1; every compared Play! frame is one flat colour |
| pixelperfect | FAIL | +1 | 125 | 120 | 2 | 0.000100 | 0.983335 | 3 | 0 | 0 | onset recomp - / Play! -: offset +1; every compared Play! frame is one flat colour |
| png-texture | PASS | +3 | 125 | 120 | 0 | 0.999955 | 0.999968 | 107 | 0 | 0 |  |
| texstream | PASS | +3 | 125 | 120 | 0 | 0.999979 | 0.999980 | 6 | 0 | 0 |  |
| textures | PASS | +2 | 125 | 120 | 0 | 0.999983 | 0.999983 | 4 | 0 | 0 |  |
| vsync | FAIL | +1 | 112 | 112 | 2 | 0.960636 | 0.999290 | 2 | 0 | 0 | program exited at frame 112 (exit 0), compared 1..112; region 160,160,320,128 (DECISIONS #40) |

**gskit-gate: interp 15/20 pass** (7/20 at e5a09b2). Fixed by the integration: atlas, bigtex
(oracle patch 4), fb, fontm (DECISIONS #38), modetest, png-texture, texstream, textures (onset
alignment, #36).

Still failing:

| example | reading |
|---|---|
| coverflow, modetesthires, hires, fhdbg (vacuous pass) | Play! cannot render 720p / 1080i (no HSINT timing for those modes: 262 HSINTs per field), so it shows a flat frame (or starts 40 frames late, hires). No usable Play! reference; a follow-up implements a per-scanline display latch and recomp-side references (DECISIONS #33 b). No skip recorded |
| pixelperfect | Now has an oracle run (patch 3 + run.sh nearest-scale rule: Play!'s dumps are 720x480). Every frame is one flat colour on both sides; frames 3 and 4 differ in flat colour (SSIM 0.0001), all others match |
| vsync | With the sprite-free region (#40) only frames 2 and 53 are below 0.97 (0.9606, 0.9608): init frames at the two mode switches (diag-c: frame 2 after SetGsCrt PAL, frame 53 after SetGsCrt NTSC); onset alignment does not cover them (offset +1); full frame it was min 0.942772 / mean 0.958712, 99 of 112 below |

Cost of this run (`--jobs 1`, VM shared with another project's build container): recomp 45.7 s
for vsync, the others a few seconds; Play! cache refreshed for all 20 (new patch set and 126
frames), 5.5-77.3 s each; compare 2392 pairs, 1295 distinct, 456-492 s at 1 process.
