# Doom baseline (M4.4, 2026-10-20)

Where recomp stands on the Doom target (TARGETS.md #5; design DECISIONS #56 and #60; port survey
docs/doom-survey.md), measured before any M4.5 work. As with docs/gskit-baseline.md, this is a
starting point and not a pass rate. It ends with the M4.5 work list. M4.5's checksum policy and
gate (Play! == recomp on all 2702 frames; the 25 native differences per frame): docs/doom-gate.md.

**Short answer: Doom already runs.** In both interpreter and translated mode, doomdemo.elf plays
Freedoom Phase 2 DEMO1 to the end: 2702 frames, gametic 2664, exit 0. Its DGEND line (gametic,
map, kills/items/secrets, health) equals the native Linux build's. 2677 of 2702 per-frame CRCs equal
the native reference. The other 25 differ by 1-11 pixels each, and the evidence points to the
engine reading stale memory, not to recomp. doom.elf boots to the title screen and runs the attract
demos, and a scripted Start press opens the main menu. No run logs an unknown syscall, an unhandled
MMIO access or an unknown RPC server, and no CDVD access happens.

## Inputs

- **Engine.** ozkl/doomgeneric `e257a09527062bfb986b6e5e0780839b6cbd5b71`, GitHub archive sha256
  `26f8f60d...a2e7`, unmodified. These are the engine objects of its own Makefile minus the X11
  backend (`tests/elf/doom/engine.list`). Sound is off (FEATURE_SOUND undefined upstream).
- **Layer (ours, GPL-2).** The DG_* functions are in `tests/elf/doom/`: `doomgeneric_ps2.c`
  (gsKit, libpad, EE timer) and `doomgeneric_headless.c` (native), which share `dg_common.h`
  (virtual clock, DG lines, exit handlers, built-in arguments).
- **IWAD.** Freedoom 0.13.0 `freedoom2.wad` (sha256 `a8772e08...cd4b`) from the release zip
  (`3f9b264f...8f59`, upstream CHECKSUM, PGP-verified with the publisher's key: TARGETS.md #5).
  `tools/doom-fetch.sh` puts it in `cache/doom/host/`, which is ignored and never committed.
- **ELFs.** `make elf` builds `tests/elf/bin/doom/doom.elf` (`17ba1613...`) and
  `doomdemo.elf` (`7c94a242...`), manifest `SHA256SUMS` `04fd19df...`. A full `make elf` and a
  doom-only rebuild through the wget path (no cache) both reproduced them byte for byte, and every
  other committed ELF stayed unchanged (`git status`: no modified ELF).
- **What the demo prints.** One line per drawn frame,
  `DGFRAME <n> gametic <g> crc <CRC-32 of the 320x200 32-bit DG_ScreenBuffer>`, and at the end of
  the timedemo
  `DGEND frames <n> gametic <g> map <m> state <s> leveltime <t> kills <k> items <i> secrets <s> health <h>`.
  Only lines starting with `DG` are compared.

## Native reference

`tools/doom-native.sh run` builds the same engine and layer with gcc 13.3 (Ubuntu 24.04,
recomp-build image) and runs it on the WAD:

```
doom-native: out/doom-native/run1 exit 0, 2702 frames, DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0
doom-native: out/doom-native/run2 exit 0, 2702 frames, DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0
doom-native: 2 runs (ASLR off) identical, == tests/elf/doom/doomdemo.expected (sha256 8268c8ba7e0f33a9f160373b0f2cc67b55cd6acf30e0a9f679cb29fe2d9ecb81); address-dependent frames under ASLR: 1256 1807 2111
```

- DEMO1 runs its full 2664 tics on MAP03 and ends with the player dead (health 0, state GS_LEVEL,
  33 kills). That is the same on every build and in every mode. There is no independent recording
  of how DEMO1 should end, so a desync of the demo against Freedoom's own intent can be neither
  confirmed nor excluded. What is established is that every build plays it the same way.
- **The native build is only deterministic with ASLR off.** With ASLR on, two runs first differed
  in 31 frames:
  - The first wipe (frames 0-27, about 80 pixels) captures a screen buffer nothing has drawn into,
    which holds stale zone memory with heap pointers in it. The demo layer now zeroes that buffer
    once before the first draw (DECISIONS #60).
  - Frames 1256, 1807 and 2111 still differ in 1-2 pixels between ASLR runs. They are listed in
    `tests/elf/doom/doomdemo.addrdep`. The reference is the ASLR-off output, from `setarch -R` in
    `docker run --security-opt seccomp=unconfined`, which the script does itself.
- The engine's own `timed 2664 gametics in 2703 realtics (34.495007 fps)` line is not compared.
  It prints `34.495003` on the PS2 build: R5900 single-precision float, not IEEE x87/SSE
  rounding. Nothing in the game state depends on it.

## Results under recomp

recomp built from this tree (`make check BUILD_DIR=build/t4 JOBS=8`: RECOMP_CHECK_OK), headless,
`--deterministic`, each run on a fresh copy of `cache/doom/host/`. Guest time for the whole demo is
5417 fields (90.4 s at 59.94 Hz).

| run | fields | result | coverage (cycles translated / total) | wall time |
|---|---|---|---|---|
| doomdemo interp | 6000 (demo ends at 5417) | exit 0; DGEND == native; 2702 frames, 2677 CRCs == native, 25 differ | 0 / 26652316497 | 381 s (0.24x real time) |
| doomdemo translated (2 rounds, fixed point, 1446/1446 functions, static coverage 99.98%) | 6000 | **identical to interp**: same DG lines, final state sha256 `ce56892e...c4c6`, stdout sha256 `b84ad995...7045` | 26651974060 / 26652316497 = 99.9987% | 81 s (1.1x real time); recomp build 427 s |
| doomdemo interp, first 600 fields | 600 | 293 frames, 291 == native (frames 161, 207 differ) | 0 | 37 s |
| doom.elf interp | 1200 | exit 0 at --frames; title screen (field 600) then the attract demo in play (field 1200) | 0 / 5278788849 | 71 s |
| doom.elf translated (1459/1459 functions, 99.99%) | 1200 | exit 0; same pictures | 5278519718 / 5278789100 = 99.995% | 24 s; recomp build 411 s |
| doom.elf interp + pad script (Start at field 300) | 400 | the main menu is open at field 400 | 0 | - |

**The 25 frames that differ from native** are 161 207 606 1256 1393 1402 1439 1444 1448 1450
1581 1582 1591 1613 1631 1653 1655 1658 1670 1807 1871 1885 2005 2111 2503. All three
address-dependent native frames are among them. To size the differences, a throwaway build of
doomdemo (not committed; same layer plus a `host:` dump of those frames) was run under recomp in
interp mode, and its frames were compared pixel by pixel with an ASLR-off native dump:

- 20 frames differ in 1 pixel, 2 in 2, one in 4, one in 5 and one in 11. The 4-, 5- and 11-pixel
  frames are short horizontal runs on a single row.
- Game state stays in lockstep throughout: the gametic of every frame, and DGEND.
- This is what the engine reading a byte or two of stale or out-of-bounds memory looks like (a
  column or span fetch past its patch, as in vanilla Doom), on a 32-bit PS2 heap rather than a
  64-bit one.

A CPU or FPU emulation fault would more likely desync the demo or damage whole spans. That is
strong evidence, not proof: running doomdemo.elf on another PS2 implementation would settle it
(M4.5, item 1).

**Other observations.**
- doom.elf interp vs translated (M4.4): the final state hashes differed (`c972ec55...` vs
  `0e625c6d...`) and so did cycles_total (5278788849 vs 5278789100), while stdout was identical.
  **Fixed in M4.5 (DECISIONS #61):** translated code read the timers at its block's start cycle
  and took interrupts and the --frames stop only at back-edges. Now both modes write the same
  hash.json for 1200 fields (every per-field record; final state `c972ec55...`, cycles_total
  5278788849); doomdemo too (all 5417 records, final `ce56892e...`, unchanged).
- IOP/kernel lines, all expected:
  - `SetSyscall`/`GetEntryAddress`/`SetGsCrt`/`_SetTLBEntry` HLE notes;
  - libcglue's `rom:ROMVER` probe;
  - doom.elf: `rom0:SIO2MAN`/`rom0:PADMAN` -> HLE padman, and libpad's XPADMAN probe "RPC server
    of a module that is not loaded" (as in gsKit modetest).
- `host:` side effects: the engine mkdirs `./.savegame/` in the host directory (configdir ".").
  It writes no config file: the demo uses non-existent config names and exits through I_Error,
  so M_SaveDefaults never runs.

## M4.5 work list

1. **Checksum policy (the gate's core question).** Exact CRC equality with the native build is not
   reachable for about 1% of frames without changing the engine, because those frames read
   address-dependent stale memory. Options, cheapest first:
   - (a) The gate compares the gametic sequence and DGEND exactly, and per-frame CRCs exactly
     except for an explicit, committed list of frames (today's 25, each checked to be a
     pixel-level difference), with a pixel-count bound per frame from a dump variant.
   - (b) Make the exact reference a second PS2 implementation: Play! (the oracle) running
     doomdemo.elf with the same `host:` WAD. Same 32-bit heap layout, so CRCs should match recomp
     exactly if Play!'s EE heap and stack setup equal ours. Needs Play!'s host: device on a
     28 MB file.
   - (c) PLAN's fallback: SSIM >= 0.97 vs Play!.

   Recommendation: (a) for the gate, plus (b) once as the independent check that the 25 frames
   are memory effects. Whichever is chosen needs a DECISIONS entry.
2. **Windows == Linux.** Nothing has run on Windows yet (the Linux box has none, #52). Build
   doomdemo/doom for x86_64-windows and run the DG-line comparison on the Windows PC.
3. **Interp vs translated on the real-clock build.** doom.elf's 251-cycle drift between modes:
   find where translated code accounts cycles differently around timer reads (or accept it and
   gate only doomdemo across modes). The acceptance asks for both modes.
4. **Sound (optional, not in the gate).** doomgeneric's sound needs `-DFEATURE_SOUND` (a compile
   flag, the source stays pristine) and our own `sound_module_t`. That means mixing the WAD's DMX
   SFX lumps (8-bit PCM, 11025 Hz) in software and feeding audsrv
   (`audsrv_set_format(11025 or 22050, 16, 2)`, `audsrv_play_audio` per tic). The audsrv HLE of
   M4.2 already serves this path. Music (MUS -> OPL/MIDI synthesis) is a much larger job: skip it
   or play it silent.
5. **Saves on the memory card (optional).** Saves go to `host:/.savegame/` today. Using `mc0:`
   would need a config/save directory the engine takes from `configdir`, which is hard-wired to "."
   without ORIGCODE, so it needs either a cwd change in the layer (`chdir("mc0:/DOOM")` before
   D_DoomMain) or a pristine-source-preserving alternative. Check that libcglue's chdir to `mc0:`
   works with the M4.3 device.
6. **Performance is not a blocker.** Translated mode runs the demo faster than real time headless
   (81 s for 90 s of guest time) with the CRC and 320x200 conversion on the EE. Live play is not
   possible yet: the runtime has no window and no real-time pacing outside --deterministic, and
   the Doom layer builds no sound (M4.6 review S9; post-M4 item, DECISIONS #67).
7. **Nothing missing in the platform layer for the demo path.** No CDVD, no new syscalls, no new
   IOP modules, no GS features beyond gsKit's sprite/CT32 upload, no host file-size issue (the
   28 MB WAD is read through fileio in both modes).

## Reproduce

```
tools/doom-fetch.sh [--pgp]                       # cache/doom/: archive, zip, host/freedoom2.wad
make elf                                          # tests/elf/bin/doom/*.elf (+ every other ELF), byte-identical
tools/doom-native.sh build                        # build slot
NOBUILD=1 tools/doom-native.sh run                # title slot: 2 ASLR-off runs == doomdemo.expected, 4 ASLR runs
make check BUILD_DIR=build/t4 JOBS=8              # recomp in build/t4
# per ELF and mode (build container; recomp build under a build slot, the run under a title slot):
R=/work/build/t4/linux-release/recomp; H=<fresh dir with a copy of cache/doom/host/freedoom2.wad>
$R build tests/elf/bin/doom/doomdemo.elf --platform ps2 --target x86_64-linux --out build/t4/doom-interp \
  --no-package --jobs 8 --rounds 1 --no-translate --profile-frames 1 --host-dir $H
$R build tests/elf/bin/doom/doomdemo.elf --platform ps2 --target x86_64-linux --out build/t4/doom-translated \
  --no-package --jobs 8 --profile-frames 300 --host-dir $H
(cd $H && build/t4/doom-<mode>/doomdemo/x86_64-linux/doomdemo --headless [--no-translate] --frames 6000 \
  --deterministic --host-dir $H --trace trace.json > stdout 2> stderr)
grep '^DG' stdout | diff - tests/elf/doom/doomdemo.expected   # 25 DGFRAME lines differ, DGEND equal
# doom.elf: the same with --frames 1200 (translated: --profile-frames 600), --dump-dir/--dump-frames 300,600,900,1200;
# pad: --pad-script with "300 0 start" / "310 0 none", --frames 400, --dump-frames 400
```

The runs above used a throwaway wrapper of exactly these commands (`runs/m44/run.sh`, not
committed; `runs/` is ignored).
