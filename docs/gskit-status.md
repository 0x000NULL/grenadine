# gsKit SSIM gate: runner and status (M3.6)

The M3 gate (STATUS.md "Milestone: M3", PLAN.md stage 7c): every one of the 20 gsKit examples
(docs/gskit-baseline.md) renders with luma SSIM >= 0.97 against Play! on every frame of 120,
recomp frame N against Play! frame N+offset, offset = the onset difference (docs/oracle.md
"Frame alignment", "Onset alignment"; "SSIM"). Gate scope:
DECISIONS #33 (fontm and pixelperfect are compared as rendered; a hires example whose Play!
reference is unusable gets a recorded per-example decision). The four hires examples are checked
against own references or locks, not Play! ("What each hires example verifies" below).

**Current results: docs/gskit-results.md** (both modes, every row, one run on the M3.6d tree).

## Running the gate

From the repo root on the host (Git Bash). It needs the `recomp-build` and `recomp-oracle`
images and a release build of recomp in the `recomp-build` volume:

    tools/gskit-gate.sh [--translated] [--jobs N] [--timeout S] [--stride K] [NAME...]

- `NAME...` defaults to every row: the 20 examples, then the extra rows of the tsv
  (pixelperfect-rgba, hires-teapot; DECISIONS #47). With no NAME the script ends with the
  all-row `summary` step.
- `RECOMP=/work/build/<dir>/linux-release/recomp` (a path inside the container, default
  `/work/build/linux-release/recomp`) picks the recomp binary; `GATE_BUILD` the `--out` dir of
  the example builds (default `/work/build/gskit-gate/<mode>`, on the build volume);
  `GATE_RUNS` the output dir (default `runs/gskit-gate`).
- `--jobs N` (default 2): ELFs built and run at once (rows of one ELF run one after another), and
  SSIM processes (capped at 3). On this host with other projects' containers: `--jobs 1`.
- `--timeout S` (default 600): per row, for the recomp build, the recomp run and the Play! boot.
- `--stride K`: compare every K-th frame only. For a quick look; the summary then says it is
  not a gate result. The gate uses all 120.
- `--translated`: build with the normal profile loop (`--profile-frames 120`) and run without
  `--no-translate` (M3.6c).
- `RECOMP_JOBS=N` (env): `recomp build --jobs N` for the example builds (default 3). A cold
  translated build compiles 500-2300 emitted TUs: 8-50 min per example at `RECOMP_JOBS=2`, so give
  `--timeout` room (or re-run: ninja keeps finished objects); warm rebuilds take 3-40 s.

The steps of `tools/gskit-gate.py`, each in its container (each fits a 10-minute command when
split by name lists, which is how the M3.6d run was made):

1. **recomp** (build container): `gskit-gate.py recomp <mode> [NAME...]`. Every build gets
   `--host-dir <fresh copy>` (M3.5c: passed to every profile run). Interp mode builds with
   `--rounds 1 --no-translate --profile-frames 1`. Then it runs the binary `--headless
   [--no-translate] --frames 125 --deterministic --host-dir <fresh copy of the row's host dir>
   --dump-dir runs/gskit-gate/<mode>/<name>/recomp`, cwd = the copy. Logs: `build.log`,
   `stdout.txt`, `stderr.txt`, `recomp.tsv` (exit codes, seconds, frames dumped, **the recomp
   binary's sha256, the checkout's commit and dirty state**, DECISIONS #51).
2. **oracle** (oracle container): `ORACLE_IMAGE=<id> gskit-gate.py oracle [NAME...]` runs
   `tools/oracle/run.sh <elf> --frames 126 --all-frames --host-dir <fresh copy>` into
   `runs/gskit-gate/oracle/<name>/`. That directory is a cache: its `KEY` holds the ELF sha256, a
   hash over the host dir's files, a sha256 over the Play! patch set (`docker/oracle.Dockerfile` +
   `docker/oracle/*`), the sha256 of run.sh and ssim.py, the recomp-oracle image id (`$ORACLE_IMAGE`,
   required; gskit-gate.sh passes `docker image inspect -f '{{.Id}}' recomp-oracle`) and the frame
   count. A matching KEY skips the boot; KEY is only written after run.sh exits 0.
3. **compare** (build container): `gskit-gate.py compare <mode> [--update-golden] [NAME...]`.
   Offset = Play!'s first non-flat frame minus recomp's, if in [-3, +5], else +1 (DECISIONS #36);
   if neither side has a non-flat frame, the first change of flat colour (#43). The offset must
   equal the one locked in `tests/golden/gskit/offsets.tsv` (#51). For 120 frames N from the first
   recomp frame whose partner exists: luma SSIM (gated) and RGB SSIM (reported, #51) of recomp
   `frame_N.png` vs Play! `frame_{N+offset}.png`, after the row's region. Each distinct pair is
   computed once and cached in `runs/gskit-gate/ssim-cache.tsv` by file hashes (#51); identical
   pixels give exactly 1.0. stdout is compared with Play!'s (#50). Output:
   `runs/gskit-gate/<mode>/<name>/ssim.tsv` (frame, luma, rgb, picture, settle/switch),
   `<name>/row.tsv`, and `runs/gskit-gate/<mode>/summary.tsv` + `summary.md` for the names given.
   A missing golden file is an error; `--update-golden` writes the goldens and the offset lock from
   this run (review the frames before committing them; #47).
4. **summary** (either container): `gskit-gate.py summary <mode>` builds summary.tsv/.md over every
   row from the row.tsv files; exit 0 iff every gated row passes and all rows used one recomp build.

Result per row: PASS (all 120 frames compared, min >= 0.97, stdout check passed, offset as
locked, picture order right), FAIL (any of those not met, or fewer than 120 frames compared because
the recomp run stopped early or a frame's size differs from Play!'s; a row with `exit=early` whose
program returned from main with exit 0 before `--frames`, with Play!'s stdout equal, is compared only
up to that frame, DECISIONS #37/#50), BUILD_FAIL, NO_ORACLE (Play! run failed), SKIP (excluded by the
decision table). Rows with `gate=no` are measured and shown but not counted (#47). The step exits 1
unless every gated row passes. "frames_drawn" is the number of frames the recomp run dumped, i.e.
VBLANKs reached. "below" counts frames under 0.97. The note "every compared Play! frame is one
flat colour" marks a pass that proves nothing.

### Gate decisions: `tools/gskit-gate.tsv`

Tab-separated `name  region  decision  reference  first  settle  options`; the file's header
documents every column. `region` is `x,y,w,h`, `mask:<name>` (rectangles a named function computes
from the frame size: vsync's travel-ring mask, #48) or `skip`; `decision` must name the
DECISIONS.md entry. `reference`: `play` (default), `analytic:<name>` (a picture computed in the gate
from the example's own data; the best of several candidates, which one is recorded) or `golden`
(tests/golden/gskit/<name>.sha256: a regression lock). `first`: first recomp frame of the window.
`settle` K: the first K recomp frames of each video mode are compared and listed but not gated
(#44). `options`: `elf=`, `period=`, `exit=early`, `stdout=exact|digits|skip`, `gate=no`
(#47, #49, #50).

| row | region | reference | first | settle / options | decision |
|---|---|---|---|---|---|
| vsync | mask:vsync | play | 1 | 2; exit=early, stdout=digits | #40, #44, #48, #50 |
| modetest | - | play | 1 | stdout=skip | #50 |
| modetesthires | - | analytic | 7 | | #42 |
| hires | 0,0,150,448 | analytic | 64 | | #42 |
| fhdbg | - | analytic (3 pictures) | 182 | period=60 | #42, #49 |
| coverflow | - | golden (regression lock only) | 10 | | #42 |
| pixelperfect-rgba | - | play | 1 | elf=pixelperfect, gate=no | #47 |
| hires-teapot | 150,0,490,448 | golden (regression lock only) | 64 | elf=hires | #47 |

### What each hires example verifies (Q4)

Play! cannot show 720p/1080i (DECISIONS #42), so none of these four is checked against Play!:

| example | checked | not checked |
|---|---|---|
| modetesthires | the whole 1280x720 picture, every frame of 7..126, SSIM vs a picture computed from the example's texture formula, bilinear, the DIMX dither with entry 15 = 0 (gsInit.c:530) and the 5-bit store (0.999361) | the display resample, which the reference shares with recomp (#42) |
| fhdbg | the whole picture, frames 182..301, SSIM vs the three stand-in cards through gsKit's psm16 dither and the interlaced layout (0.996849); the order and 60-frame period of the three pictures (#49) | frames 242/243 (the switch band), the shared resample |
| hires | SSIM of the 150-px strip left of the teapot vs the background card (0.987955); the other 77 % (teapot, checker boxes) only by the regression lock hires-teapot: identical to the reviewed frames 64..183 | that the teapot itself is right: no independent reference |
| coverflow | regression lock only: every PNG of frames 10..129 identical to the reviewed golden | that the frames are right: reviewed by eye once (#42), no independent reference |

The two locks run in `make check` (ctest `e2e_gskit_locks`).

### Cost (this host)

The M3.6d run (docs/gskit-results.md): SSIM 2632 frame pairs per mode, 1484 distinct; interp
computed in parts at one process (~490 s for alpha+atlas+basic+bigtex, ~25 min in all),
translated 57 s (1022 pairs from the cache). The two oracle batches of all 17 Play! runs: 5-70 s
each (vsync 70 s).

## `make check`: e2e_gskit_frames and e2e_gskit_locks

The gate needs the oracle image, so `make check` carries cheaper regression tests instead.

ctest `e2e_gskit_frames` (tests/e2e/gskit_frames.cmake) builds basic, cube and clut (no host
assets) interp-only, runs each twice (six runs, three at a time) to `--frames 120 --deterministic
--dump-dir`, and requires every frame 1..120 to be byte-identical between the two runs and to the
sha256 in `tests/golden/gskit/frames.sha256` (360 lines). 25-70 s here. For an intended pixel
change: re-run the gate on them (`tools/gskit-gate.sh basic cube clut`), then regenerate the golden:

    cmake -DRECOMP=<recomp> -DROOT=<checkout> -DOUT=<dir> -DUPDATE=ON -P tests/e2e/gskit_frames.cmake

ctest `e2e_gskit_locks` (tests/e2e/gskit_locks.cmake, DECISIONS #47) runs the gate's own `recomp
interp` and `compare interp` steps on the two golden rows, coverflow and hires-teapot, with its
outputs in the build tree (26 s under ASan). For an intended change of those frames: review them,
then `gskit-gate.py compare interp --update-golden coverflow hires-teapot` after deleting the
golden file(s) to replace.

## Results

**docs/gskit-results.md** has the full tables (every row, both modes, recomp sha256, commit and
dirty state of the run). M3.6d, 2026-10-14: **interp 21/21 and translated 21/21 gated rows pass**
(the 20 examples + the hires-teapot lock); the diagnostic row pixelperfect-rgba FAILs in both
(0.944956 in the example's -0.5 offset phase, 0.998982 in its 0.0 phase; DECISIONS #47, Q9).
Translated and interp give the same numbers in every row (every Play! pair of the translated run came from the cache, i.e. identical PNGs). Translated coverage (M3.6c,
build.json): 99.53-100 % on every example.

### Cross-host: Windows native == Linux (M3.6c)

`pwsh tools\gskit-cross.ps1 -Mode interp|translated [-Names a,b] [-SkipBuild] [-Recomp <path in
container>] [-GateBuild <gate --out dir>]` (DECISIONS #46): builds each example for x86_64-windows in
the build container (tools/gskit-cross.sh, the gate's flags and `--out` dir), runs that build's Linux
binary there and the .exe natively on this Windows 11 host, both `--headless --frames 120
--deterministic --hash-out --dump-dir` on a fresh copy of the host dir; pass = both exit 0,
hash.json byte-identical, every frame PNG's sha256 identical. Output: `out\gskit-cross\<mode>\`
(`summary.md`, per example linux/win hash.json and frame sha256 lists).

**interp 20/20 same, translated 6/6 same** (2026-10-14, the M3.6c build, a9865fa).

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
