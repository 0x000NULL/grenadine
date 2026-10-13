# gsKit examples baseline (M3.1, 2026-09-23)

This baseline records where the recompiler stops on the gsKit example programs (TARGETS.md #3,
AFL-2.0), the M3 gate set: "every gsKit example renders; SSIM >= 0.97 vs Play! over 120
frames". It measures a starting point, not a pass rate, and ends with the M3 work list, grouped
and ordered by how many examples need each item. It follows docs/samples-baseline.md (M2.1). No
GS rasteriser and no HLE was implemented for it.

## Inputs

- **Source.** The ps2dev image (`sha256:79c24d37...daf6`) installs gsKit's libraries and
  headers under `$GSKIT` but not the examples. `$GSKIT/lib/pkgconfig/gsKit.pc` records the
  commit they were built from: `8ef73d05f022d14b3ded7c70cba670fe333ed61a` (2026-09-16, then
  `origin/master`). `tests/elf/gskit.mk` fetches GitHub's archive of that commit into
  `/tmp/gskit-examples-build` inside `recomp-ps2dev` and checks its sha256
  (`1d601761...e313`) before building. The source never enters the repo; a reference clone
  used for this survey lives in the `recomp-build` volume at `/work/build/ref/gsKit`.
- **Build.** The ps2dev image has no CMake, which is what gsKit builds its examples with. A
  throwaway container (`apk add cmake pkgconf`, not part of any build) ran gsKit's own
  `make all` and `cmake --build build -v`. gskit.mk replays those compile and link lines
  verbatim with the same working directory and object paths. The flags are the toolchain file's
  EE flags, RelWithDebInfo `-O2 -g -DNDEBUG`, CMake's IPO `-flto=auto -fno-fat-lto-objects`,
  and `-DHAVE_LIBJPEG/PNG/TIFF`. The library order is the same too. There is one difference: it
  links the image's installed `libgskit*.a`/`libdmakit.a` (same commit) rather than an in-tree
  rebuild. `objcopy --strip-debug` then removes ~5.5 MB of uncompressed DWARF from the
  libjpeg/libtiff users (57 MB -> 12 MB for the set). Loadable sections and the symbol table
  are untouched, and recomp never reads DWARF.
- **Equivalence.** After the same `--strip-debug`, all 20 ELFs are byte-identical to the ones
  gsKit's own CMake build produced at the same path in the throwaway container
  (`same=20 diff=0`). This also shows that the image's installed libraries match an in-tree
  build of 8ef73d0.
- **Reproducibility.** `gskit-clean` + `gskit` was run twice from nothing. The two
  `tests/elf/bin/gskit/SHA256SUMS` were identical (sha256 `e37c8209...b862`), and
  `sha256sum -c` passed on all 27 entries (20 ELFs + 7 assets).
- **Legal.** libcglue carries `rom:ROMVER`, as in the samples. fontm/pixelperfect name
  `rom0:FONTM` and modetest* name `rom0:SIO2MAN`/`rom0:PADMAN`; those are strings only, not
  BIOS data. `tools/legal-scan.sh` therefore gains a check-2 exclusion for
  `tests/elf/bin/gskit/*.elf` and a check-5 manifest rule for `tests/elf/bin/gskit/SHA256SUMS`
  (DECISIONS #27). Both were tested in both directions on the staged index: LEGAL_OK with them;
  without the vsync.elf manifest line, `LEGAL: tests/elf/bin/gskit/vsync.elf not in ...`; and
  without the exclusion, `LEGAL: BIOS signature in: tests/elf/bin/gskit/alpha.elf ...`.

## Assets

Every example except basic, clut, clutcsm, cube, modetest*, vsync and linuz-texture loads its
data by a relative path. libcglue resolves that against `host:/` (argc is 0 under the HLE), so
the runtime's `--host-dir` must hold the files. gsKit's LICENSE is AFL-2.0, but the repo does
not record where its images came from. Only files that are evidently gsKit's or ps2dev's own
work were copied, to `tests/elf/bin/gskit/host/<example>/`:

| example | file | why it is kept |
|---|---|---|
| alpha | alpha.tiff | the "gsKit 0.3 Antialiased!" banner (TIFF metadata: made by the gsKit author for gsKit) |
| png-texture | test.png | the same gsKit banner |
| texstream | texstream.png | rainbow + "A" test image, added with the example by the gsKit author (2007) |
| fontm | test.bmp | 4-bit blue scribble, added with gsKit 0.3 |
| pixelperfect | 128x128.png, 132x132.png | line-pattern test cards whose text names the test |
| textures | ps2dev.jpg | the ps2dev logo |

Not copied (the examples run without them and print their own "failed to load" line):

- **Photographs:** fb/textures `bsdgirl.bmp` (a person), coverflow's five covers, fhdbg's
  three backgrounds and hires `fhdbg.jpg` (stock-style photos; two show the PlayStation logo
  and console).
- **Art of unknown origin:** bigtex's 640x480 render and atlas's runner sprite sheet.
- **Fonts not under AFL:** font's `dejavu.bmp`/`.dat` (DejaVu/Bitstream Vera licence),
  `arial.fnt`, `lucida.fnt`.
- **The IJG test image:** textures `bitmap.raw`.

**Own stand-ins (M3.5d).** Every file in the two lists above, except arial.fnt/lucida.fnt
(font.c never loads them), now exists as our own procedural test card or own 5x7 bitmap font,
with the upstream name, format and dimensions, under `host/<example>/`. They are generated
byte-for-byte by `tools/gskit-assets.py` (stdlib python3 in the build container) and ledgered in
LICENSES.md. All 8 examples load them without a loader error.

**linuz-texture is not built.** Its `sample.c` embeds a drawing of a third-party commercial
character as a T8 image, so its ELF would carry it.

Consequence for the M3 gate: atlas, bigtex, coverflow, fb (background), fhdbg, font, hires
(background) and textures (2 of 3 images) cannot "render" what upstream intends from the
copied data alone. The work list therefore has an item for own stand-in assets.

## Survey: every example

The render path is common to all of them. `gsKit_init_global` defaults to NTSC 640x448,
interlaced FIELD mode, frame buffer CT24, Z32, double buffering and Z on.
`gsKit_init_screen` then does the following:

- GS_RESET, CSR = 0, `GsPutIMR(0x7F00)` and `SetGsCrt`.
- PMODE turns on read circuit 2 only (ALP 0x80); DISPFB1/2, DISPLAY1/2 (MAGH/MAGV, DW/DH) and
  BGCOLOR are set.
- A GIF A+D packet sets FRAME/ZBUF/XYOFFSET/SCISSOR/PRMODECONT/COLCLAMP/DIMX/DTHE/TEXA/TEST.

Primitives are queued (oneshot or persistent) in **UCAB memory (0x30000000 alias)** and sent
as a GIF DMA chain. Each `gsKit_queue_exec` first waits for the previous FINISH (polls CSR
FINISH) and appends a FINISH write. `gsKit_sync_flip` clears and polls CSR VSINT, then flips
DISPFB2. `gsKit_clear` draws 64-pixel-wide flat sprites with Z test off. Textures go
host->local only: IMAGE transfers with BITBLTBUF/TRXPOS/TRXREG/TRXDIR 0, through the
TexManager or `gsKit_texture_upload`. No example uses fog, mipmaps, local->local or
local->host transfers, FBA or VU1/VIF.

| example | what it draws | textures / CLUT | state beyond the default | display | IOP / kernel beyond the base |
|---|---|---|---|---|---|
| alpha | gouraud quad, moving translucent sprite, textured sprite from a TIFF | CT32 (RGBA TIFF) | ALPHA (Cs-Cd)*As+Cd, ATE toggled; FB CT24, Z16S | 640x448i field, double buffer; persistent queue | libtiff pulls `time()` -> libcdvd `sceCdReadClock` (RPC 0x80000593) |
| atlas | 176 textured sprites from a 320x320 atlas, UVs advance each frame | CT32 (RGBA PNG), CLAMP | FB CT24, Z16S | as alpha | - |
| basic | persistent: line strip, triangle strip, lines, points, quad, fan (Z on), gouraud quad + triangle, scissored triangle, sprite; oneshot: moving translucent sprite + 3 translucent sprites | none | PrimAlpha on, ZTST on/off, SCISSOR change; FB CT24, Z32 | as alpha | - |
| bigtex | 640x480 texture as a striped sprite, width animates | CT24 (BMP), nearest, CLAMP | Z off | as alpha | - |
| clut | fullscreen sprite of a T8 320x240 texture; 256-entry CLUT rewritten and re-uploaded every frame (palette cycling) | T8 + CT32 CLUT (CSM1), TexManager invalidate | FB CT24, Z16S | as alpha | - |
| clutcsm | fullscreen T8 sprite, CT16 CLUT in CSM2 (256x1) with TEXCLUT; manual `gsKit_texture_send` | T8 + CT16 CLUT CSM2, TEXCLUT | FB CT24, Z16S | as alpha | - |
| coverflow | five 512x512 8-bit covers + alpha "reflections", scrolling | T8 + CT32 CLUT (8-bit BMP), bilinear | ALPHA fix 128; FB CT16S dithered, Z16S | **720p hires, 3 passes** | GS HSINT interrupt (gsHires) |
| cube | rotating cube, gouraud triangle list, math3d on the EE | none | ZTE, PrimAA (AA1), PrimAlpha; FB CT24, Z32 | as alpha | - |
| fb | "fire": T8 320x200 texture regenerated (rand) and re-uploaded each frame, 16x16 CT32 CLUT, bilinear scaled to full screen; BMP sprite on top | T8 + CT32 CLUT, CT24 | Z off; persistent queue | as alpha | - |
| fhdbg | three 1920x1080 JPEG backgrounds, one per 60 frames | CT24 (JPEG) | FB CT16S dithered, Z off | **1080i FRAME hires, 3 passes** | `sceCdReadClock` (libjpeg); GS HSINT |
| font | BMP+DAT bitmap font, 5 colours, scaled and multi-line text | CT24 (BMP) font texture | ALPHA FRONT2BACK; FB CT16, Z16; persistent | as alpha | - |
| fontm | ROM font (FONTM) text, a textured BMP, 4 moving translucent sprites | T4 + CT32 CLUT (FONTM pages, 4-bit BMP), bilinear | ALPHA; FB CT24, Z32 | as alpha | **`rom0:FONTM` (BIOS file: never available)** |
| hires | lit teapot (gouraud triangles), FHD JPEG background, dither matrix changed every frame | CT24 (JPEG), bilinear | ZTE, AA1, DIMX per frame; FB CT16S, Z16S | **1080i FRAME hires, 3 passes**, display offset | `sceCdReadClock` (libjpeg); GS HSINT |
| modetest | two nested quads; pad cycles 480i/480p/576i/576p/720p/1080i, field/frame, size, offset | none | FB CT16, Z16, single buffer | all modes; `_GetGsDxDyOffset` via GetSyscallHandler | **loadfile `rom0:SIO2MAN`/`rom0:PADMAN` + libpad** (RPC 0x80000006, padman) |
| modetesthires | as modetest through gsHires | none | as modetest | all modes, hires | as modetest + GS HSINT |
| pixelperfect | 128/132 px test cards, nearest vs bilinear, half-pixel offset toggled every 60 frames, FONTM labels | CT24 (RGB PNG), T4 FONTM | FB CT24, Z off, ALPHA | **480p 704x480 non-interlaced** | `rom0:FONTM` |
| png-texture | RGBA PNG over a moving translucent sprite | CT32, ATE toggled | FB **CT32**, Z16S; persistent | as alpha | - |
| texstream | RGBA PNG sprite via TexManager streaming | CT32, ATE toggled | FB CT24, Z16S | as alpha | - |
| textures | raw 256x256 quad (textured strip), BMP sprite, JPEG sprite; persistent | CT24 | FB CT24, Z16S | as alpha | `sceCdReadClock` (libjpeg) |
| vsync | basic's scene; own INTC VBLANK_S handler (display/unlock), polls CSR VSINT; PAL 640x512 for 50 vsyncs, then re-init NTSC for 60; returns from main | none | as basic | **PAL** then NTSC, SetGsCrt twice | AddIntcHandler(VBLANK_S), GsPutIMR |

## Method

The tool was built with `docker compose run --rm -e BUILD_DIR=build/t37 build make build`
(linux-release, ninja -j3). Each ELF then went through:

```
recomp build <elf> --platform ps2 --target x86_64-linux --out build/t37/gskit --rounds 1 \
  --no-translate --no-package --profile-frames 120
<bin> --headless --no-translate --frames 120 --deterministic --host-dir <copy of host/<name>> \
  --hash-out hash.json
```

Every run used a fresh copy of the example's asset directory (empty for the others).
Interpreter mode only: the question is where the guest stops, not coverage. Each run took about
30 s (build + 120 frames).

## Results

Every example builds (`recomp build` exit 0; the profile run ends at its 120-frame budget).
Every run exits 0 at `--frames 120` with 120 frame records (in the UCAB experiment below,
vsync instead returns from main at frame 112). The per-frame state hash differs on every frame for all 20. That says nothing
about rendering: the hash covers Ctx and RAM, and a guest spinning in a poll loop changes its
registers every frame. There is no frame output yet, so "animated vs frozen" cannot be read
from the hash. The findings below come from stderr and stdout.

| name | exit | frame 120 | stdout (guest) | first blocker, in order (stderr beyond the common lines) |
|---|---|---|---|---|
| alpha | 0 | yes | - | `iop: unknown RPC server id 0x80000593: bind answered with sd = NULL`: libcdvd's S-command server (sceCdReadClock via libcglue's RTC). The bind retries forever before `gsKit_init_screen` (no SetGsCrt line) |
| atlas | 0 | yes | `Failed to load PNG file: runner_atlas.png`, `gsKit: unsupported PSM 5` | SetGsCrt; `unhandled mmio write 0x10171c00` (+ ~140 more addresses): **UCAB stores** |
| basic | 0 | yes | - | SetGsCrt; `unhandled mmio write 0x1012e880`, `unhandled mmio read 0x1032ee40` (~300 lines): UCAB |
| bigtex | 0 | yes | `BMP: Failed to load bitmap: bigtex.bmp` | UCAB (write 0x10130d00...) |
| clut | 0 | yes | `Tex VRAM Range = 0x0 - 0x17FFF` | UCAB |
| clutcsm | 0 | yes | VRAM range + the 16x16 CLUT dump (17 lines, matches the source) | UCAB |
| coverflow | 0 | yes | HIRES banner, 5x `BMP: Failed to load bitmap: covers/...`, `unsupported PSM 192/182` | UCAB (~1000 lines) |
| cube | 0 | yes | - | UCAB |
| fb | 0 | yes | `BMP: Failed ... bsdgirl.bmp`, CLUT/VRAM report (16 lines) | UCAB |
| fhdbg | 0 | yes | - | RPC 0x80000593 bind; no stdout at all (the bind loop is reached before its banner shows) |
| font | 0 | yes | `BMP: Failed to load bitmap: dejavu.bmp`, `Error uploading font bmp!` | UCAB (~2260 lines) |
| fontm | 0 | yes | `Failed to open FONTM from ROM0` | UCAB (~4100 lines) |
| hires | 0 | yes | - | RPC 0x80000593 bind |
| modetest | 0 | yes | HIRES banner | `iop: unknown RPC server id 0x80000006`: LOADFILE server (`SifLoadModule("rom0:SIO2MAN")` in pad_init), bind retries forever |
| modetesthires | 0 | yes | HIRES banner | RPC 0x80000006 (same) |
| pixelperfect | 0 | yes | `Failed to open FONTM from ROM0` | UCAB |
| png-texture | 0 | yes | `alpha`, texture 320x240, VRAM range: **test.png loaded** | UCAB |
| texstream | 0 | yes | - | UCAB |
| textures | 0 | yes | - | RPC 0x80000593 bind |
| vsync | 0 | yes | `callback_id = 3` | UCAB; never leaves `render_frame` |

Common stderr lines, in this order: `kernel: SetSyscall (116) ...`,
`kernel: GetEntryAddress (91) ...`, `iop: iopheap load (no ROM / host files) 0x00000003:
rom:ROMVER` (gsKit_check_rom's GetRomName falls back to NTSC), then the `--frames 120 reached`
and `deterministic:` lines. Not one unhandled syscall appears.

**The UCAB alias is the blocker for 14 of the 20.** gsKit builds its render queues through
`p | 0x30000000`, the uncached-accelerated alias that ps2sdk's crt0 maps with `_InitTLB`.
`recomp/mem.h` folds guest addresses with `& 0x1FFFFFFF`, which is right for 0x0/0x2/0x8/0xA,
but 0x3xxxxxxx lands on 0x1xxxxxxx, the MMIO window. Every queue store is therefore dropped as
"unhandled mmio" and the DMA (MADR = address - 0x30000000) sends stale RAM. The FINISH write
never reaches the GIF, so the second `gsKit_queue_exec` spins in `gsKit_finish` forever.

**Confirmed by a scratch experiment**, a patched copy in the build volume and not a repo
change: `mem_host_ptr` mapped 0x3xxxxxxx to RAM (`addr & 0x0FFFFFFF` before the physical
mask). With that, basic, clut, cube and fontm lose every unhandled-MMIO line and run to frame
120. vsync completes both loops and returns from main at frame 112:
`We have managed to render 263708 frames in 50 vsyncs in PAL mode` / `... 316454 frames in 60
vsyncs in NTSC mode`. Those counts are ~5000 queue submissions per vsync, because drawing is
instant and the DMA costs only 16 + 2Q cycles (DECISIONS #23). Hardware is far slower, so
vsync's frame counts will differ from Play! until GS drawing time is modelled. That matters
only for its stdout, not its frames.

**GIF packet statistics** (PRIM kinds / IMAGE transfers per frame) were not added: they need a
runtime change outside this task's file set. Until UCAB is fixed they would show only garbage.

## M3 work list, grouped (order = how many of the 20 examples need it)

**0. Prerequisites outside the GS** (nothing renders until these land):

| item | examples | count |
|---|---|---|
| UCAB alias: 0x30000000-0x31FFFFFF -> RAM (runtime `mem.h` fast path + interpreter/emitter, ABI-visible; ps2sdk's `_InitTLB` also maps 0x20000000 uncached, already folded) | all but alpha, fhdbg, hires, textures, modetest, modetesthires reach it first; those 6 hit it right after their own blocker | 20 |
| libcdvd S-command RPC 0x80000593 with `sceCdReadClock` answering a pinned, deterministic RTC (and the CD init server 0x80000592 if the client binds it) | alpha, fhdbg, hires, textures | 4 |
| LOADFILE RPC 0x80000006 (`SifLoadModule` of `rom0:SIO2MAN`/`rom0:PADMAN` -> HLE module table) + padman RPC (libpad) with a scripted "no buttons" pad | modetest, modetesthires | 2 (M4 pad work, needed early) |
| Own stand-in assets (made for this repo, same file names/formats/dimensions) or an explicit gate exclusion, decided before the SSIM gate | atlas, bigtex, coverflow, fb, fhdbg, font, hires, textures | 8 |
| `rom0:FONTM` is BIOS data and never available. Decide whether the gate accepts "renders everything except FONTM text" (Play!'s HLE BIOS has no FONTM either, so both sides lack it) | fontm, pixelperfect | 2 |

**1. GS features** (after item 0; counts over the 20):

| # | feature | examples | count |
|---|---|---|---|
| 1 | Display circuits: PMODE (circuit 2 only, ALP), DISPFB2 flip each frame, DISPLAY2 DX/DY/MAGH/MAGV/DW/DH, BGCOLOR, SMODE2 INT/FFMD; read out the displayed buffer as the frame | all | 20 |
| 2 | Frame buffer write with FRAME (FBP/FBW/PSM/FBMSK), XYOFFSET, SCISSOR, PRMODECONT, COLCLAMP; `gsKit_clear` flat sprites | all | 20 |
| 3 | GIF A+D + PACKED vertex kicks: SPRITE (flat) | all (clear) | 20 |
| 4 | FINISH -> CSR.FINISH after the drawing it follows (exists; keep ordering once drawing takes time) | all | 20 |
| 5 | Interlaced field mode (640x448, FFMD field, half-height frame per field) | alpha, atlas, basic, bigtex, clut, clutcsm, cube, fb, font, fontm, png-texture, texstream, textures, vsync, modetest* (480i/576i/1080i) | 16 |
| 6 | Host->local IMAGE transfers: BITBLTBUF/TRXPOS/TRXREG/TRXDIR 0, HWREG stream, **swizzled writes** in the destination PSM | alpha, atlas, bigtex, clut, clutcsm, coverflow, fb, fhdbg, font, fontm, hires, pixelperfect, png-texture, texstream, textures | 15 |
| 7 | Textured SPRITE/triangles with TEX0/TEX1/CLAMP (CLAMP and REPEAT), UV (and STQ for the 3D texture calls), TEXFLUSH, modulate (TFX 0) with 0x80 vertex colour | same 15 | 15 |
| 8 | Z buffer: ZBUF, TEST ZTE/ZTST (GEQUAL; ALWAYS for clears), ZMSK; PSMZ32 (basic, cube, fontm, vsync), PSMZ16S (alpha, atlas, clut, clutcsm, coverflow, hires, png-texture, texstream, textures), PSMZ16 (font) | all but bigtex, fb, fhdbg, pixelperfect, modetest, modetesthires (ZBuffering off: ZBUF masked, ZTST ALWAYS) | 14 |
| 9 | Frame PSMs: CT24 (alpha, atlas, basic, bigtex, clut, clutcsm, cube, fb, fontm, pixelperfect, texstream, textures, vsync = 13), CT16S (coverflow, fhdbg, hires = 3), CT16 (font, modetest* = 3), CT32 (png-texture = 1), all with exact page/block/column swizzles | all | 20 |
| 10 | Alpha blending ALPHA (A,B,C,D,FIX), PrimAlpha (PRIM ABE), PABE | alpha, basic, coverflow, cube, font, fontm, pixelperfect, png-texture, texstream, vsync, hires (AA1 only) | 11 |
| 11 | Texture PSMs: CT24 (bigtex, fhdbg, font, hires, pixelperfect, textures = 6), CT32 (alpha, atlas, png-texture, texstream = 4), T8 + CLUT (clut, clutcsm, coverflow, fb = 4), T4 + CLUT (fontm, pixelperfect = 2); TEXA for CT24/CT16 alpha expansion | the 15 of item 6 | 15 |
| 12 | Bilinear filtering (TEX1 MMAG/MMIN linear, sprite UV sampling at texel centres) | coverflow, fb, fhdbg, fontm, hires, pixelperfect | 6 |
| 13 | CLUT: CLD load control, CSM1 CT32 (clut, fb, coverflow, fontm, pixelperfect), CSM2 CT16 + TEXCLUT (clutcsm), per-frame CLUT reload (clut) | clut, clutcsm, coverflow, fb, fontm, pixelperfect | 6 |
| 14 | Gouraud shading (IIP), triangles/strips/fans, lines, line strips, points; top-left rule, 12.4 fixed point | basic, vsync, alpha, cube, hires | 5 |
| 15 | Hires mode: GS interrupt line 0 from **HSINT/VSINT when unmasked in IMR** (today only SIGNAL/FINISH/EDWINT raise it, DECISIONS #23), per-scanline CRTC position (the next pass is drawn while the CRTC shows the previous one), partial frame buffers | coverflow, fhdbg, hires, modetesthires | 4 |
| 16 | Non-NTSC video modes: 480p (pixelperfect), 720p (coverflow), 1080i FRAME (fhdbg, hires), PAL (vsync), all of them (modetest*); `_GetGsDxDyOffset` and the VBLANK rate per mode (the clock is NTSC-only, DECISIONS #20) | coverflow, fhdbg, hires, modetest, modetesthires, pixelperfect, vsync | 7 |
| 17 | Alpha test (TEST ATE/ATST/AREF/AFAIL) | alpha, png-texture, texstream | 3 |
| 18 | Dithering DTHE + DIMX (matrix changed per frame in hires) | coverflow, fhdbg, hires | 3 |
| 19 | Antialiasing (PRIM AA1) | cube, hires | 2 |
| 20 | Scissor that differs from the frame | basic, vsync (same scene) | 2 |
| - | Not needed by any example: fog (FOG/FOGCOL), mipmapping (MIPTBP, LOD), local->local and local->host transfers, FBA, DATE/destination alpha test, PATH1/PATH2 (VU1/VIF), T8H/T4HL/T4HH, PSMCT16S textures | - | 0 |

Ordering for M3 (the 5 simplest examples reach the gate first):

- **basic**, **vsync** and **cube**: flat/gouraud primitives, Z, blending, no textures, no
  assets needed.
- **clut** and **clutcsm**: T8/CLUT textures from EE memory, no assets.
- **png-texture**, **texstream** and **alpha**: CT32 textures from copied assets; alpha needs
  the cdvd clock.
- **textures**, **bigtex**, **atlas**, **fb** and **font**: stand-in assets.
- **fontm** and **pixelperfect**: FONTM decision.
- **coverflow**, **fhdbg**, **hires** and **modetest\***: hires, HD modes and pads.

## Oracle notes (for the SSIM gate)

- Play! must get the same `host:` directory (`tests/elf/bin/gskit/host/<example>/`) so both
  sides fail to load the same files.
- The hires examples warn that emulators show only part of the screen. The SSIM reference for
  coverflow/fhdbg/hires/modetesthires needs review against what Play! actually shows.
- vsync and fb print or draw frame- or cycle-count-dependent content (vsync's frame counts,
  fb's `rand()` fire, which depends only on the call count per frame). Their frames compare
  only once per-frame work matches.

## Status after M3.3 (2026-09-23)

M3.3 landed the four prerequisites of work-list group 0 that do not depend on the GS (DECISIONS
#30):

- the UCAB alias (`recomp/mem.h` decodes 0x3xxxxxxx as RAM, ABI 7),
- the cdvdfsv S-command server with a fixed RTC (2000-01-01 00:00:00),
- LOADFILE against an HLE module table, and
- padman in both libpad protocols with one DualShock 2 on port 0 and no buttons pressed.

`rom0:` is now an empty device: `rom0:FONTM` fails with -ENOENT.

**Method.** The same as above, but built from `build/t39` (after `make check`) with
`runs/m33/gskit.sh`. Each example got a fresh copy of its host directory, then:

```
recomp build <elf> ... --rounds 1 --no-translate --no-package --profile-frames 120
<bin> --headless --no-translate --frames 120 --deterministic --host-dir <copy> --hash-out ...
```

This baseline was taken while M3.4 (GS local memory) was being built concurrently, so the GS
side is whatever the tree held at 12:22-12:37 PT. "Frames drawn" counts entries into
`gsKit_sync_flip`, or `gsKit_queue_exec(_real)` where LTO inlined the flip, taken from the
profile run's `trace.json`. A 120-frame run that submitted and flipped 119-120 times has had
every queue reach FINISH, because each `gsKit_queue_exec` waits for the previous FINISH first.

**Result.** All 20 build and exit 0. 19 stop at `--frames 120`; vsync returns from main at
frame 112, as in the scratch experiment. **Not one example logs an unhandled MMIO access, an
unknown RPC server or an unknown syscall.** The only IOP lines are the pre-existing
`iopheap load ... rom:ROMVER` probe and, in fontm/pixelperfect, `fileio: rom0: has no files`.

In modetest*, libpad binds the XPADMAN id (0x80000100) before falling back to rom0:PADMAN's
0x8000010F. That miss is now logged as "RPC server of a module that is not loaded" (the table
knows it), not as an unknown server. Real hardware gives the same answer.

| name | frames drawn / 120 | stdout (guest) | what remains |
|---|---|---|---|
| alpha | 1 | - (alpha.tiff loads: no "Loading Failed!") | the cdvd clock blocker is gone. After the first frame it spins in gsKit's VRAM allocator (`_blockAlloc`, inlined in `_main`, pc 0x102f88): its weight loop only ends when a free block fits, i.e. gsKit sees a texture larger than all free VRAM. **Cause not identified yet** (texture size/PSM as decoded, or the VRAM pointer); follow-up |
| atlas | 1 | `Failed to load PNG file`, `unsupported PSM 5` | missing asset. The failed load leaves PSM 5, `gsKit_texture_size` returns -1 and `_blockAlloc(0xFFFFFFFF)` spins forever. That is gsKit's own behaviour and would hang on hardware too. Needs the stand-in asset (group 0) |
| basic | 120 | - | GS rendering (M3.4/M3.5) |
| bigtex | 120 | `Failed to load bitmap: bigtex.bmp` | stand-in asset; GS. `gs: HWREG data without a running host->local transfer` (the failed BMP's upload) |
| clut | 120 | VRAM range | GS |
| clutcsm | 120 | VRAM range + CLUT dump (matches the source) | GS |
| coverflow | 2 (queue_exec_real) | 5x `Failed to load bitmap`, `unsupported PSM 192/182` | missing covers, so the same `_blockAlloc` spin as atlas (pc 0x103930); then hires HSINT (GS item 15) |
| cube | 120 | - | GS |
| fb | 120 | `Failed ... bsdgirl.bmp`, CLUT/VRAM report | stand-in asset; GS |
| fhdbg | 2 (queue_exec_real) | HIRES banner, 3x `jpeg: error opening FILE` | the cdvd clock blocker is gone (libjpeg reached). Waits in WaitSema for the hires pass driven by GS HSINT (GS item 15, not raised: DECISIONS #23); stand-in assets |
| font | 120 | `Failed ... dejavu.bmp`, `Error uploading font bmp!` | stand-in asset; GS |
| fontm | 120 | `Failed to open FONTM from ROM0` | GS; **gate decision at M3.6** (below) |
| hires | 2 (queue_exec_real) | HIRES banner, `jpeg: error opening FILE`, VRAM used/free | the cdvd clock blocker is gone. Waits for HSINT (GS item 15), 0.56 G of 0.59 G cycles idle; stand-in asset |
| modetest | 116 | pad init: `PortMax: 2`, `SlotMax: 1`, `The device has 2 modes ( 4 7 )`, `It is currently using mode 4`, `Enabling dual shock functions`, 3x `Please wait ... EXECCMD` / `Pad OK!`, `infoPressMode: 1`, `enterPressMode: 1`, `# of actuators: 2`, `padSetActAlign: 1`, then `Mode: 480i 704x452 GS_FIELD ...` | LOADFILE + padman work. The mode list does not change without input: scripted pad input is M4. GS; the other video modes (GS item 16) |
| modetesthires | 120 | as modetest, `Mode: 720p 1280x720 GS_FRAME`, VRAM used/free | as modetest + HSINT |
| pixelperfect | 1 | `Failed to open FONTM from ROM0` (the PNGs load) | the same unexplained `_blockAlloc` spin as alpha (in `gsKit_TexManager_bind`, pc 0x102bf8); follow-up. **Gate decision at M3.6** (below). `gs: HWREG data without a running host->local transfer` once |
| png-texture | 120 | `alpha`, texture 320x240, VRAM range | GS |
| texstream | 120 | - | GS |
| textures | 120 | `Failed to load texture: bitmap.raw`, `Failed ... bsdgirl.bmp`, ps2dev.jpg 128x24 loaded | the cdvd clock blocker is gone (libjpeg loads ps2dev.jpg). Stand-in assets; GS |
| vsync | returns at frame 112 | `callback_id = 3`, `263708 frames in 50 vsyncs` (PAL), `316454 frames in 60 vsyncs` (NTSC) | drawing takes no GS time, so its frame counts differ from hardware and Play! (see the UCAB experiment above) |

**rom0:FONTM needs a gate decision at M3.6 (fontm, pixelperfect).** FONTM is BIOS data and will
never be available (no BIOS, CONTRIBUTING.md rule 2). The failure is now the one ps2sdk expects for a
missing file: `open("rom0:FONTM")` returns -ENOENT, the rom0: device exists but is empty.
gsKit prints `Failed to open FONTM from ROM0`, `gsKit_fontm_upload` returns -1, and the example
carries on without the ROM font. Play!'s HLE BIOS has no FONTM either (its run prints the same
line), so both sides of the SSIM comparison lack the text. M3.6 must record whether the gate
accepts "everything but the FONTM text" for these two, or excludes them.

**Order for M3.4/M3.5 (unchanged, minus the blockers).** basic, vsync and cube; then clut and
clutcsm; then png-texture and texstream. alpha and pixelperfect need the allocator spin
explained first. atlas and coverflow need stand-in assets before they get past the first frame.
