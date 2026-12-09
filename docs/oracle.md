# Play! oracle (M3.2)

pipeline stage 7c: "oracle comparison: Play! (built-in HLE BIOS, `--elf`/`--disc`) under xvfb —
frames SSIM >= 0.97, stdout exact". This page covers the headless Play! runner that produces the
oracle's frames and stdout, how its frame numbers line up with recomp's `--frames N`, and the
SSIM definition the M3 gate uses. The recomp side is `--dump-dir <dir> [--dump-frames a,b,c]`
(M3.4, DECISIONS "GS local memory"): `frame_NNNN.png`, 640x448 RGB, written at the same instant
`--frames N` stops at. The comparison itself is a later task (M3.6).

Legal: Play! (https://github.com/jpd002/Play-) is BSD-2-Clause and boots bare ELFs with its own
HLE BIOS. There is no Sony BIOS in the image, the repo, or any run, and none may be added. Inputs
are the repo's own legal test ELFs only. Ledger rows are in LICENSES.md ("Play! oracle build",
"recomp-oracle runtime packages") and TARGETS.md (row `oracle`).

## Build and run

    gmake oracle-image     # docker compose build oracle            -> image recomp-oracle
    gmake oracle-smoke     # tools/oracle/smoke.sh in that image     -> ORACLE_SMOKE_OK

Neither is part of `make check` (the image is heavy). SSIM's unit test does run in `make check`:
it needs only python3, which the build image already has.

Run one ELF (inside the container; paths are relative to the repo root):

    docker compose run --rm oracle sh tools/oracle/run.sh <elf> --frames 30,60,90,120 \
        --out runs/oracle/<name> [--host-dir <dir>] [--timeout S] [--keep-home] [--all-frames]

Outputs in `<out>/`:

| file | contents |
|---|---|
| `frame_NNNN.png` | 640x448 RGB, the picture Play! presents at retroarch frame N (see "Frame alignment") |
| `stdout.txt` | guest stdout of the run with the largest N |
| `stdout_NNNN.txt` | guest stdout of every other run |
| `stderr_NNNN.txt` | guest fd 2, only when non-empty |
| `retroarch_NNNN.log` | retroarch + core log |
| `meta.json` | Play! commit, submodules digest, retroarch version, ELF sha256, host dir, per-run size / exit code / seconds |

Each requested frame is a separate boot of a fresh Play! instance (fresh `$HOME` and config,
because Play! appends to `ps2_stdout.txt`). retroarch can only screenshot at the end of
`--max-frames`, so one run per frame is the patch-free way to get several frames. The results
are byte-identical from run to run: graph.elf frames 10 and 22 have the same sha256 over three
boots, and `smoke.sh` checks this. For many frames per ELF use `--all-frames` (oracle v2, below):
one boot writes every frame up to the largest requested one.

## Image

`docker/oracle.Dockerfile` is a two-stage build on ubuntu:24.04.

- **build stage.** Clones Play! at the pinned commit **83700b2c31e593bc94e845b4b31b797be84dda59**
  (2026-09-03, the commit the M1/M2 reference reads used) with its submodules, applies the four
  patches below, and builds the libretro core only:
  `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_LIBRETRO_CORE=ON -DBUILD_PLAY=OFF
  -DBUILD_TESTS=OFF -DBUILD_PSFPLAYER=OFF`, then `ninja -j3 play_libretro` (DECISIONS #9).
- **runtime stage.** Ubuntu's `retroarch` 1.18.0, `xvfb`, Mesa `libgl1-mesa-dri` (llvmpipe,
  forced by `LIBGL_ALWAYS_SOFTWARE=1`), `libopengl0`, `libglew2.2`, `python3`, and the core at
  `/opt/play/play_libretro.so`, with `PLAY_COMMIT`, `PLAY_SUBMODULES`, `License.txt` and the
  patches copied next to it.

Final image: 1.58 GB. Cold build: 3 min 25 s (apt, clone, 414 ninja steps at -j3); a rebuild
after a patch change takes about 2 min.

### Boot path: the libretro core boots a bare .elf

`retro_get_system_info` advertises `elf|iso|cso|isz|cue|chd`, and `retro_load_game` sends any
`BootableUtils::IsBootableExecutablePath` path to `CPS2OS::BootFromFile`, so no Qt/SDL frontend
was needed. retroarch loads it with `-L play_libretro.so <elf>` under
`xvfb-run -s "-screen 0 1280x1024x24"`.

### Patch 1 (`docker/oracle/play-force-vblank-flip.patch`)

Without it the core hangs. `CGSHandler::SetVBlank()` calls `Flip()`, and that only presents when
a GS general register was written since the last flip (`m_regsDirty`). The core's `retro_run()`
blocks in `ProcessSingleFrame()` until something is presented. So a program that stops drawing
(graph.elf after its 20th sprite) or never draws (hello.elf, every ps2autotests ELF) stops
producing retroarch frames, and `--max-frames` never fires. The first attempt timed out that
way. Even for programs that draw every frame, retroarch would be counting "frames with drawing"
instead of VBLANKs.

The patch changes `Flip()` to `Flip(FLIP_FLAG_FORCE)` in `SetVBlank` (1 line). Play! already
defines that flag as "force presenting even if nothing was drawn this frame". It changes only
whether the host-side present runs, not the emulation. The patch file explains itself and is
applied with `git apply` at build time, so the pinned upstream tree stays verifiable.

### Patch 2 (`docker/oracle/play-dump-frames.patch`): oracle v2, see below

Inert unless `PLAY_DUMP_DIR` is set (then no GL call and no file, so v1 runs are unchanged).

### Patch 3 (`docker/oracle/play-crt-present.patch`): presentation follows the CRT size

Host-side presentation only (DECISIONS #35). Upstream sets the libretro presentation window to the
CRT size once, at init, so after the guest's SetGsCrt to PAL (640x512) or 480p (720x480) the picture
was drawn off-centre into a stale 640x448 window (PAL 32 rows down, 480p 40 columns left and 16 rows
down: vsync.elf's PAL part, pixelperfect.elf). The patch resets the window to the current CRT size
before each flip, and the size the GS thread presents at follows SetCrt in GS command-queue order
(`m_presentCrtMode`), so a flip queued before a mode switch is still presented at the old size
(vsync.elf's Play! frame 52 was the PAL picture squeezed into 640x448). EE timing still switches
at the SetCrt call, as upstream.

### Patch 4 (`docker/oracle/play-ct24-packet-carry.patch`): PSMCT24 across IMAGE packets

`CGSHandler::TransferWriteHandlerPSMCT24` restarted its 3-byte grouping at every GIF IMAGE packet.
gsKit sends textures in 0x7FFF-qword packets (524272 bytes = 3 * 174757 + 1), so from texel 174757
on every pixel of a 640x480 CT24 upload (bigtex.elf) was rotated (R <- G, G <- B, B <- R). The GS
consumes IMAGE data as one stream for the whole TRXREG area; the patch carries the byte phase
across calls (DECISIONS #35). Transfers whose packets are multiples of 3 bytes are unchanged.
recomp's `transfer::hwreg` already treats the data as one stream.

### retroarch settings that matter (written per run by `run.sh`)

- `video_scale = 1.0` and `aspect_ratio_index = 21` (square pixels): the viewport equals the
  core's 640x448 geometry, so each screenshot is the core's image 1:1. Before these settings, the
  screenshot was a scaled 1439x1079 window grab.
- `video_smooth = false`, no shader or filter; `video_gpu_screenshot = false`.
- `video_vsync = false`, `audio_driver = null`, `audio_sync = false`: runs as fast as it can.
- Core options: `play_res_multi = 1x`, `play_presentation_mode = Original Size`,
  `play_bilinear_filtering = false`.
- `XDG_CONFIG_HOME` must be unset. Play!'s Linux `GetPersonalDataPath()` prefers it over
  `$HOME/.local/share`, and when it was set, Play! never read our `config.xml`.
- Play! `config.xml` sets `iop.fileio.stdlogging = true` (below) and, with `--host-dir`,
  `ps2.host.directory`.

## v2: one boot, every frame (`--all-frames`, M3.6a)

The M3 gate compares 120 frames x 20 examples; at one boot per frame (v1) that is 2400 boots.
`run.sh <elf> --frames K --all-frames --out <dir>` boots once to frame K and writes
`frame_0001.png` .. `frame_KKKK.png`, the same files v1 would write for each of those frames.
The other outputs are as in v1 for a single run of frame K (`stdout.txt`, `retroarch_KKKK.log`,
`meta.json` with `"mode": "all-frames (v2, one boot)"`). Default (no flag) stays v1.

How: patch 2 adds 22 lines to `CGSH_OpenGL_Libretro::PresentBackbuffer()`, the function that hands
each finished picture to retroarch (`video_cb(RETRO_HW_FRAME_BUFFER_VALID, 640, 448)`). Right
before that call, with `PLAY_DUMP_DIR` set, it binds the present framebuffer for reading,
`glReadPixels` the 640x448 RGBA image (exactly what retroarch then draws 1:1 and screenshots), and
writes `frame_NNNN.pam` (netpbm PAM, top row first). N counts the core's video callbacks from 1,
the same count retroarch's `--max-frames` uses. `run.sh` then converts dumps 1..K-1 to RGB PNGs
with `ssim.write_png` (alpha dropped) and keeps retroarch's own screenshot as frame K. Every v2 run
checks itself: it fails unless the core's dump of frame K has the same pixels as retroarch's
screenshot of frame K from the same boot. Exception (patch 3): after a CRT size change retroarch keeps
its 640x448 window and nearest-scales the core's frame into it; then the screenshot must be exactly
that nearest scaling of the dump (`video_smooth = false`), frame K becomes the native-size dump like
every other frame, and the screenshot is kept as `frame_KKKK.retroarch.png`.

Validated (2026-10-13, image built with both patches; v1 = the default path of that image):

| check | result |
|---|---|
| graph.elf, v2 one boot to 30 vs v1 frames 1..30 (30 boots) | all 30 frames pixel-identical |
| graph.elf frame 10 / 22, sha256 of decoded RGB pixels | ac325820... / 04695a8d..., v1 == v2 |
| gskit/basic.elf, v2 one boot to 121 vs v1 frames 31, 61, 121 | 876f1391... / 50ae0aef... / e834b0c7..., v1 == v2 |
| `smoke.sh` step 4 | graph v2 to 23 == v1 at frames 2, 3, 10, 22, 23 |

The PNG files themselves differ in bytes (retroarch's encoder vs `write_png`), never in pixels;
compare frames with `ssim.read_png`, not by file hash.

Cost on this host: basic.elf to frame 121 takes 5.6 s wall in v2 (3.8 s boot + 1.8 s PNG
conversion of 120 frames) against 3.4 s for one v1 boot of frame 121, and against 7.5 s for the
three v1 boots 31, 61, 121. 120 frames in v1 would be 120 boots (several minutes per example).

## Stdout capture

Play! writes the guest's fd 1 to `<data dir>/ps2_stdout.txt` only when the preference
`iop.fileio.stdlogging` is true (`Iop_Ioman.cpp`, off by default in release builds), so
`run.sh` sets it. Everything that reaches the IOP ioman stdout ends up in that file:

- EE `printf` through ps2sdk `write` -> SIF fileio (the ps2autotests path),
- IOP `printf` (`Iop_Stdio.cpp`),
- EE byte stores to the SIO TX register **0x1000F180**. `Ee_SubSystem.cpp` forwards them to the
  same stdout, so freestanding **hello.elf is captured too**.

The debug-exit store to 0x1000FFF0 means nothing to Play!: hello.elf keeps running (idle) until
the frame limit ends the run. That is harmless.

| input | Play! stdout vs expected |
|---|---|
| tests/elf/bin/hello.elf (SIO) | **identical** to hello.expected |
| tests/elf/bin/autotests/ee/alu.elf | **identical** to alu.expected (real hardware) |

### How much to trust the oracle on CPU tests: all 24 ps2autotests

All 24 conformance ELFs ran at `--frames 120`. Each program had finished well before that; every
stdout had the full line count. Results against the real-hardware `.expected`:

| result | tests |
|---|---|
| identical (11) | ee/alu, ee/branch, ee/lsudelay, ee/muldiv, ee_fpu/branch, ee_fpu/transfer, ee_simd/compare, ee_simd/funnel, ee_simd/logic, ee_simd/shuffle, vu0_macro/integer |
| differs (13, `diff` +/- line count) | ee/branchdelay (2: branch in a delay slot), ee/lsu (2: one `lwr` lane), ee_cop0/performance (4: PCR counters never change), ee_fpu/arithmetic (166), ee_fpu/branchdelay (4), ee_fpu/compare (8), ee_fpu/convert (10), ee_fpu/fcr (18: FCR31 sticky/cause flags), ee_fpu/muldiv (310), ee_fpu/sqrt (74), ee_simd/arithmetic (54), ee_simd/muldiv (526), vu0_macro/transfer (10: CTC2 to VI16-VI19 masking) |

recomp itself is at 23/24 in both modes (docs/autotests-status.md). **Play! is not a CPU
oracle.** On FPU flags and rounding, MMI multiply/divide, delay-slot corner cases, COP0 counters
and VU0 control registers, real-hardware `.expected` files beat Play!. Use Play!'s stdout as a
check of kernel/IOP/HLE-visible behaviour (what gets printed, in which order, whether the
program gets there), not of arithmetic bits. Any stdout mismatch between recomp and Play! has to
be settled against hardware-derived data before recomp changes.

## Frame alignment

- **Play! side.** retroarch frame F is the F-th `retro_run`. With the patch, each `retro_run`
  consumes exactly one presentation, and Play! presents at every VBLANK start. So frame F is the
  picture at Play!'s F-th VBLANK start. The first `retro_run` also boots the ELF.
- **recomp side.** `--frames N` stops at the first safe point at or after the N-th VBLANK start,
  cycle ceil(N x 24600576 / 5) (DECISIONS #20).

**Measured on graph.elf.** The ps2sdk graph sample clears, then draws one 100x100 sprite per
`graph_wait_vsync` (20 sprites), then `graph_shutdown` blanks the display. That makes it a frame
counter.

- Play! frames 1-30 (`run.sh --frames 1,...,30`): frames 1-2 black; frame F shows **F-2**
  sprites for F = 3..22 (lit pixels rise by one sprite per frame, from 11088 at F = 3 to 69945 at
  F = 22); frames 23+ black.
- recomp interpreter, stopped with the `--frames F` rule: a throwaway harness linked against the
  t38 release libraries read GS XYZ2 at the stop. By then the GS has received **F-1** sprites for
  F = 2..21, and all 20 from F = 21 on.

**Rule: recomp `--frames N` corresponds to Play! frame N+1 (ELF boot).** Play! runs one VBLANK
behind: its first field goes to booting the ELF through its HLE BIOS, while recomp starts at the
entry point on cycle 0. Compare recomp's dump at N with `frame_{N+1:04d}.png`. The rule was
measured on the bare-ELF boot only. The disc boot (`--disc`, M4 Doom) must be measured again.

**Onset alignment (gsKit gate, DECISIONS #36).** +1 holds only while the guest's boot path costs
the same virtual time on both sides. It does not once the guest loads files or inits a pad:
Play!'s EE idle heuristic (Ee_IdleEvaluator SEMACHECKER: 100 WaitSema /
SignalSema on one semaphore with no interrupt in between = "idle") throttles libpng's
malloc/stdio-lock-heavy phases by 7.8-11 M EE cycles; its fileio RPCs cost 3-10 k cycles each
(4800/600-tick EE/IOP slices) where recomp's HLE costs 0; and its padman answers padInfoMode
with 0 modes, so modetest skips the DualShock setup recomp (and real padman) spend fields on.
`tools/gskit-gate.py compare` therefore aligns each example by construction on an observable
event: offset = Play!'s first non-flat frame minus recomp's (the first picture the guest shows),
accepted in [-3, +5], else +1; recomp frame N is compared with Play! frame N + offset over 120
frames starting at the first recomp frame whose partner exists. Both sides run 5 frames past 120
for this. The offset is printed per example, so a timing change still shows. If neither side ever
shows a non-flat frame (pixelperfect, DECISIONS #43), the onset is the first frame whose flat colour
differs from frame 1's on each side (same range, else +1).

**Settle frames (per example, DECISIONS #44).** `tools/gskit-gate.tsv` column `settle` K: the first
K recomp frames of each video mode (frame 1 and every frame whose canvas size differs from the frame
before) are compared and listed in ssim.tsv (marked `settle`) but not gated. Used for vsync (K = 2),
whose second field after each gsKit_init_screen scans the buffer the guest redraws all field long.

**Early exit (DECISIONS #37).** If recomp returns from main (exit 0) before `--frames` at VBLANK
E and Play!'s stdout has as many lines as recomp's (it reached the same end of the program), the
gate compares only up to recomp frame E (vsync.elf: E = 112 on both sides).

Resolution: Play! presents the display circuit at CRT size, 640x448 for NTSC (graph's 512x512
framebuffer is stretched horizontally). recomp's frame dump produces the same CRT-sized image
(ps2/gs/display.h: Play!'s display-rectangle rule, then an exact-integer bilinear stretch to
640x448, which leaves a 640x448 picture unchanged), so recomp `frame_N.png` is compared with
Play! `frame_{N+1}.png` directly. `ssim.py --crop WxH` exists for small size differences.

## SSIM (`tools/oracle/ssim.py`)

Plain Python 3 stdlib (zlib + struct). No numpy, no stb, no new dependency. It includes a
minimal PNG reader for colour types 0/2/3/4/6 at depths 1-16, non-interlaced, and a writer used
by the test. Definition:

- Wang, Bovik, Sheikh and Simoncelli (IEEE TIP 2004), eq. 13, on an **8x8 uniform (box) window
  with stride 1** over every position where the window fits ("valid", no padding). The result
  is the plain mean over those windows (MSSIM).
- Population statistics (divide by 64). **L = 255, K1 = 0.01, K2 = 0.03**, C1 = (K1 L)^2,
  C2 = (K2 L)^2.
- Colour: the default `--channels luma` uses BT.601 Y = 0.299 R + 0.587 G + 0.114 B, computed
  exactly as the integer 299R + 587G + 114B with L scaled to 255000. `--channels rgb` averages
  the SSIM of R, G and B. Alpha is dropped.
- All window sums are exact integers. Only the per-window formula uses floats, so the value is
  reproducible bit for bit across hosts. Identical inputs give exactly 1.0.
- `ssim.py a.png b.png [--channels luma|rgb] [--min T] [--crop WxH]` prints `%.6f`. The exit
  code is 1 when the value is below `--min`, and 2 for bad input or mismatched sizes.
- Speed: 0.5 s for one 640x448 pair.

Unit test `tools/oracle/ssim_test.py` (in `make check`, prints `SSIM_TEST_OK`):

| case | result |
|---|---|
| identical, luma and rgb | exactly 1.0 |
| PNG write/read round trip | lossless |
| 1-pixel shift | 0.571874 |
| 3-pixel shift | -0.268960 (below the 1-pixel shift, as required) |
| 3x3 box blur | 0.742868 |
| uniform noise | -0.021893 (< 0.2) |
| symmetry | exact |
| two constant greys (100 vs 120): closed form (2ab + C1)/(a^2 + b^2 + C1) | 0.983610924998 (luma and rgb, error < 1e-12) |
| CLI: `--min`, size mismatch -> 2, `--crop` | ok |

**The 0.97 gate is lenient.** Play!'s graph.elf frames 10 and 11 differ by one whole sprite,
and their SSIM is still 0.984. So an off-by-one frame alignment would pass the PLAN's
threshold. Frame alignment must be right by construction (the rule above), not inferred from
SSIM. For the record, frame 10 vs frame 20 is 0.915 (rgb).

## Runtime per example (this host, image recomp-oracle)

| run | wall time |
|---|---|
| hello.elf, `--frames 5` | 2.3 s |
| graph.elf, one frame (<= 30) | ~1.9 s per requested frame (30 frames: 57 s) |
| each ps2autotests ELF, `--frames 120` | 3.4-8.0 s |
| `gmake oracle-smoke` (hello, alu, graph x 6 boots, graph v2 x 1 boot) | 16 s |
| basic.elf, `--frames 121 --all-frames` (v2, frames 1..121) | 5.6 s |

## What Play! gets right and wrong on current targets

- **Right:** hello.elf stdout via SIO; ee/alu and 10 more autotests byte-exact; graph.elf
  renders 20 sprites, one per VBLANK, then blanks on `graph_shutdown`, deterministically.
- **Wrong or unknown:** the 13 autotests above (FPU/MMI/COP0/VU0 control details). The gsKit
  targets and the rest of the ps2sdk samples have not been run under the oracle yet.
