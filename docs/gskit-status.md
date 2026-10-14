# gsKit SSIM gate: runner and status (M3.6b)

The M3 gate (STATUS.md "Milestone: M3", PLAN.md stage 7c): every one of the 20 gsKit examples
(docs/gskit-baseline.md) renders with luma SSIM >= 0.97 against Play! on every frame of 120,
recomp frame N against Play! frame N+1 (docs/oracle.md "Frame alignment", "SSIM"). Gate scope:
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
- `--translated`: build with the normal profile loop and run without `--no-translate` (M3.6c).
  Not exercised yet; its 120-frame profile rounds will hit the 120 s profile cap on vsync
  (DECISIONS #34).

`tools/gskit-gate.sh` runs three steps of `tools/gskit-gate.py`, each in its container:

1. **recomp** (build container). Every build gets `--host-dir <fresh copy>` (M3.5c: passed to
   every profile run). Interp mode builds with `--rounds 1 --no-translate --profile-frames 1`: no
   translation follows from that profile run, and one frame keeps vsync far from the profile run's
   120 s cap (vsync's interp build takes 8.6 s). Then it runs the binary
   `--headless --no-translate --frames 120 --deterministic --host-dir <fresh copy of
   tests/elf/bin/gskit/host/<name>> --dump-dir runs/gskit-gate/<mode>/<name>/recomp`, cwd = the
   copy (the pattern of runs/m35b-verify/gskit.sh). Logs: `build.log`, `stdout.txt`,
   `stderr.txt`, `recomp.tsv` (exit codes, seconds, frames dumped) next to the frames.
2. **oracle** (oracle container). `tools/oracle/run.sh <elf> --frames 121 --all-frames
   --host-dir <fresh copy>` into `runs/gskit-gate/oracle/<name>/`. That directory is a cache: its
   `KEY` file holds the ELF sha256, a hash over the host dir's files (relative path + sha256), a
   sha256 over the Play! patch set (`docker/oracle.Dockerfile` + `docker/oracle/*`) and the frame
   count. A matching KEY skips the boot; KEY is only written after run.sh exits 0.
3. **compare** (build container). For N = 1..120: `ssim.py`'s luma SSIM of recomp
   `frame_N.png` vs Play! `frame_{N+1}.png`, after the example's region from
   `tools/gskit-gate.tsv`. Each distinct (recomp file, Play! file) pair is computed once (static
   scenes repeat frames; both PNG writers are deterministic) and identical pixels give exactly
   1.0 without the window loop. Output: `runs/gskit-gate/<mode>/<name>/ssim.tsv` (per frame) and
   `runs/gskit-gate/<mode>/summary.tsv` + `summary.md`.

Result per example: PASS (all 120 frames compared, min >= 0.97), FAIL (min below 0.97, or fewer
than 120 frames compared because the recomp run stopped early or a frame's size differs from
Play!'s), BUILD_FAIL, NO_ORACLE (Play! run failed), SKIP (excluded by the decision table). The
step exits 1 unless every example passes. "frames_drawn" is the number of frames the recomp run
dumped, i.e. VBLANKs reached; a guest that spins without drawing still reaches all 120, and that
shows up as low SSIM, not as missing frames. "below" counts frames under 0.97. The note
"every compared Play! frame is one flat colour" marks a pass that proves nothing.

### Gate decisions: `tools/gskit-gate.tsv`

Tab-separated `name  region  decision`. `region` is `x,y,w,h` (cut from both 640x448 frames before
SSIM) or `skip`; `decision` must name the DECISIONS.md entry. Empty (header only) until the M3.6
review records one.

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

Interp mode on HEAD **e5a09b2** (M3.5c; clean worktree, release build), 2026-10-13, Play! image
`recomp-oracle` (Play! 83700b2 + the two patches). Copy of `runs/gskit-gate/interp/summary.md`.
"below" = frames under 0.97.

| name | result | frames_drawn | compared | below | min | mean | worst_frame | build | run | note |
|---|---|---|---|---|---|---|---|---|---|---|
| alpha | PASS | 120 | 120 | 0 | 0.997874 | 0.998074 | 28 | 0 | 0 |  |
| atlas | FAIL | 120 | 120 | 116 | 0.000096 | 0.872279 | 5 | 0 | 0 |  |
| basic | PASS | 120 | 120 | 0 | 0.991769 | 0.994969 | 23 | 0 | 0 |  |
| bigtex | FAIL | 120 | 120 | 114 | 0.011832 | 0.858466 | 7 | 0 | 0 |  |
| clut | PASS | 120 | 120 | 0 | 0.999879 | 0.999915 | 85 | 0 | 0 |  |
| clutcsm | PASS | 120 | 120 | 0 | 0.999990 | 0.999990 | 3 | 0 | 0 |  |
| coverflow | FAIL | 120 | 120 | 117 | 0.500091 | 0.515956 | 14 | 0 | 0 | every compared Play! frame is one flat colour |
| cube | PASS | 120 | 120 | 0 | 0.999986 | 0.999998 | 15 | 0 | 0 |  |
| fb | FAIL | 120 | 120 | 115 | 0.618803 | 0.947561 | 3 | 0 | 0 |  |
| fhdbg | PASS | 120 | 120 | 0 | 1.000000 | 1.000000 | 1 | 0 | 0 | every compared Play! frame is one flat colour |
| font | PASS | 120 | 120 | 0 | 0.999902 | 0.999905 | 4 | 0 | 0 |  |
| fontm | FAIL | 120 | 120 | 118 | 0.730554 | 0.750075 | 12 | 0 | 0 |  |
| hires | FAIL | 120 | 120 | 59 | 0.032988 | 0.609866 | 120 | 0 | 0 |  |
| modetest | FAIL | 120 | 120 | 3 | 0.000381 | 0.974884 | 3 | 0 | 0 |  |
| modetesthires | FAIL | 120 | 120 | 115 | 0.279295 | 0.309324 | 6 | 0 | 0 | every compared Play! frame is one flat colour |
| pixelperfect | NO_ORACLE | 120 | 0 | 0 | - | - | - | 0 | 0 | Play! run failed or missing |
| png-texture | FAIL | 120 | 120 | 24 | 0.000100 | 0.961394 | 6 | 0 | 0 |  |
| texstream | FAIL | 120 | 120 | 2 | 0.096878 | 0.984928 | 6 | 0 | 0 |  |
| textures | FAIL | 120 | 120 | 1 | 0.007777 | 0.991715 | 4 | 0 | 0 |  |
| vsync | FAIL | 112 | 111 | 102 | 0.712059 | 0.855154 | 31 | 0 | 0 | 1 frames differ in size (640x512 vs 640x448); recomp drew 112/120 frames (run 0) |

**gskit-gate: interp 7/20 pass** (9/20 at ccf21a2: coverflow and modetesthires changed from
vacuous passes to real failures, below).

What each failing or suspicious row means (from the per-frame `ssim.tsv`):

| example | frames below 0.97 | reading |
|---|---|---|
| fhdbg | 0 | **Vacuous pass.** Both sides are one flat colour on every frame (flagged by the runner). Hires example, DECISIONS #33 b: the M3.6 review decides it |
| coverflow | 117 (4-120) | Play! is one flat colour on every frame; since M3.5c recomp draws (SSIM ~0.50). Hires example, #33 b |
| modetesthires | 115 (6-120) | same: Play! flat, recomp draws (~0.28-0.31). Hires example, #33 b |
| hires | 59 (62-120) | recomp now draws from about frame 62 (~0.29 at 95-100), Play! starts around its frame 102; min 0.033 at 120. #33 b |
| atlas | 116 (5-120) | unchanged by M3.5c: ~0.88 at frames 100-120 |
| bigtex | 114 (7-120) | unchanged: ~0.86 steady (M3.5b: frame phase + Play! colour swap) |
| fb | 115 (3-120) | unchanged: ~0.95 steady, random fire |
| fontm | 118 (3-120) | unchanged: ~0.75 steady; rom0:FONTM absent on both sides (#33 a), so the difference is elsewhere |
| png-texture | 24 (6-87) | unchanged: startup phase, frames 88-120 pass |
| modetest, texstream, textures | 3 (3-5), 2 (6-7), 1 (4) | unchanged: first frames after boot only |
| pixelperfect | - | **NO_ORACLE, still.** Play! switches to 720x480 output partway (frames 1 and 121 are 640x448 retroarch screenshots, the core's dumps of frames 60 and 120 are 720x480), so `run.sh --all-frames` fails its frame-121 self-check (exit 1) and nothing is cached. Needs an oracle-side decision |
| vsync | 102 (2-112) | Now finishes: the run **returns from main at frame 112** (exit 0, as on Play!) after **205 s wall** (build 8.6 s, interp profile run 1 frame). Frames 113-120 do not exist, so 111 of 120 are compared and the example fails on frame count alone. SSIM ~0.72 in the PAL part (frames 2-50), 0.95-0.99 after the switch to NTSC, 0.952-0.969 at 110-112. One frame is a size mismatch: recomp's frame 51 is still 640x512 (PAL) where Play!'s frame 52 is 640x448, so recomp switches modes one frame after the N vs N+1 rule predicts |

alpha passes (min 0.9979). Every unchanged row has bit-identical SSIM to the ccf21a2 run, and
`e2e_gskit_frames` (basic, cube, clut) kept its hashes. So M3.5c moved pixels only in coverflow,
hires, modetesthires and vsync. The startup-only failures look like frame phase of the first
loaded image, not wrong pixels; the M3.6 review judges them (no exclusion is recorded).

Cost of this run (VM shared with other projects' containers): 15 min 2 s wall with `--jobs 2`
and `--timeout 900`: recomp 13-26 s per example and 205 s for vsync; Play! all cached except
pixelperfect (20.6 s, fails); compare 2272 pairs, 1307 distinct, 344 s at 2 processes.
