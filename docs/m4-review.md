# M4 independent review (ec8e8b7..4cc7150), 2026-10-20

Severity: **B** blocking (wrong behaviour that real homebrew would hit, or a test that locks in a wrong answer), **S** should fix, **N** note.

Method:
- Read the M4 diff, DECISIONS #52-#63, the gate scripts and the docs.
- Read the HLE servers side by side with ps2sdk 3304cd8. Clones are in `scratchpad/review/ps2sdk` and `ps2sdk-mc`.
- Ran a negative test of `tools/m4-gate.py summary` in a scratch clone (`scratchpad/review/neg`).
- Checked the audio dumps against their source independently (`scratchpad/review/scripts/wavfine.py`).
- Measured doomdemo old (22fd89e) against new (158b12b) under heavy-lock slots. Scripts and logs are in `scratchpad/review/emit/`.

Nothing in the repo was modified.

ps2sdk paths below are relative to the clone root.

---

## Blocking

### B1. audsrv SET_VOLUME accepts 0..100; the real IOP accepts 0..0x3FFF. The "MAX_VOLUME quirk" of DECISIONS #57 does not exist, and audtone.expected locks in the wrong answer.

**Where (recomp):**
- `platforms/ps2/src/iop/audsrv.cpp:246-253`:
  ```
  // audsrv.c accepts 0..MAX_VOLUME (100) only; the EE library sends 0..0x3FFF ...
  if (v < 0 || v > static_cast<s32>(au::kMaxVolume)) return reply_int(buf, au::kErrArgs);
  ```
- `platforms/ps2/include/ps2/iop/audio.h:47` (`kMaxVolume = 100`) and `audio_out.cpp:36` (`s * vol / 100`).
- `tests/elf/ee/audtone.expected:4` and `tests/elf/bin/samples/audtone.expected:4`: `audtone: set_volume 5`.
- DECISIONS.md #57, "including its quirks: SET_VOLUME accepts 0..100 only ... returns AUDSRV_ERR_ARGS".

**What ps2sdk 3304cd8 actually does:**
- `iop/sound/audsrv/src/audsrv.c:32` includes `"spu.h"`.
- `iop/sound/audsrv/src/spu.h:18` defines `#define MAX_VOLUME 0x3fff`. No other MAX_VOLUME exists under iop/ or common/; I grepped.
- `audsrv.c:41`: `static int core1_volume = MAX_VOLUME;`
- `audsrv.c:393-404`: `if (vol < 0 || vol > MAX_VOLUME) return AUDSRV_ERR_ARGS; core1_volume = vol; update_volume();`
- The 100 belongs only to the EE header (`ee/rpc/audsrv/include/audsrv.h`). The EE library sends `vol_values[volume/4]`, at most 0x3FFF (`ee/rpc/audsrv/src/audsrv_rpc.c:183-194`).

**Effect:**
- On hardware every EE volume is accepted, and `audsrv_set_volume(MAX_VOLUME)` returns 0.
- In recomp every EE volume from 8 to 100 returns 5 and is ignored. `set_volume(50)` sends 0x0BC2 and plays at 100% instead of about 18% of SPU full scale.
- The test asserts the bug, so this is a "test proves the wrong thing" case under rule 3.

**Fix:**
- Accept 0..0x3FFF, default 0x3FFF, scale `s * vol / 0x3FFF` (the SPU master volume is linear).
- Change both audtone.expected lines to `set_volume 0`.
- Correct DECISIONS #57. Add a unit test for set_volume(50) -> 0x0BC2 and the scaled output.
- The WAV sha256 of audtone changes, because audtone now plays at full scale with volume 0x3FFF. That is expected.

---

## Should fix

### S1. Post-store event check: a device write that schedules a future event inside the rest of the block is serviced late in translated code, so #61's "same instruction in both modes" is not true in general.

**Where:**
- `src/emit/emit.cpp:349`: `if (ctx->exited || ctx->cycles + %uu >= ctx->next_event)`. This fires only if the event is already due at the store.
- `platforms/ps2/src/dmac.cpp:265-269`: `c.done_at = ctx->cycles + transfer_cycles(moved); ... if (c.done_at < ctx->next_event) ctx->next_event = c.done_at;`. The completion is at least 16 + 2*QWC cycles in the future (`dmac.h:81-86`).

**What goes wrong:**
- A CHCR kick in the middle of a block therefore does not leave the block. The block's remaining instructions run past `done_at`, and the completion interrupt lands at the next guard, back-edge or dispatcher.
- The interpreter takes it at the first unit at or after `done_at`.
- The same applies to any MMIO write that lowers `next_event` to a future cycle, such as timer COMP/MODE.
- doomdemo and clockmodes don't exercise this case: clockmodes has no DMA phase.
- The `--strict-state` claim of #61 is therefore proven only for those guests.
- Verified by reading both sides (the emitter review's S1).

**Fix:** after a store/EI/MTC0, compare against the rest of the block, `ctx->cycles + span_of_block > ctx->next_event`, and return to the dispatcher at pc+4 if so. Add a DMAC-interrupt phase to clockmodes.c (kick a short SPR DMA mid-block, record the instruction or Count at which the handler runs, in both modes).

### S2. `m4-gate.sh --reuse-doom` accepts a Doom gate summary in which Play! (P4) and the native rebuild (P0) were never run. Verified with a negative test.

**Where:**
- `tools/m4-gate.py:776-781` requires only `DOOM_GATE_OK` and the text "strict-state on".
- `tools/doom-gate.py:375-376` makes P4 a PASS row (`"not run (--no-oracle)"`) when the oracle is skipped.
- `doom-gate.py:368` makes P0 an INFO row under `--no-native`. INFO rows "decide nothing" (`m4-gate.py:920`).

**Evidence:**
- In a scratch clone at 4cc7150, I took a copy of the real `runs/` and edited the Doom summary: options set to "oracle skipped", P0 rows deleted, and P4 replaced with doom-gate's own `--no-oracle` text.
- `m4-gate.py summary ... doom=reused` printed `| 5 | doom-gate: P4 Play! == PS2 reference | PASS | not run (--no-oracle)...` and `M4_LINUX_OK`.
- The default (non-reuse) path is fine: m4-gate.sh calls doom-gate.sh without those flags.

**Fix:**
- In `doom_rows`, also require `oracle run/cached` in the options line, and require the two P0 rows to be present and PASS.
- In doom-gate.py, make P4 under `--no-oracle` an INFO row rather than a PASS.
- Also reject a summary from a `--skip-build` run, or record that flag in the summary.

### S3. The memory-card .expected files come from the HLE itself, and they lock in two values that differ from mcman.

**How they were made:** neither DECISIONS #58 nor 5f95b6e says how `mctest.expected`, `mctestold.expected`, `mctest_run2.expected` and `mc_example.expected` were obtained. Only the host-side file hashes were derived independently; I recomputed save.dat's 5456172e... from `((i*7+3)^(i>>8))&0xFF` and it matches. The other values (free counts, result codes, ent space) are recomp's own output, and two of them are wrong against ps2sdk mcman:

**(a) mcUnformat leaves the card "seen".**
- `platforms/ps2/src/iop/memcard.cpp:878-887`: `unformat()` clears `formatted` but leaves `seen = true`, so the next `detect()` (`:473-477`) answers 0.
- `iop/memorycard/mcman/src/main.c:1079`: McUnformat sets `cardform = 0`. The next probe re-runs setdevinfos and answers -2 (sceMcResNoFormat).
- Consequences:
  - `mctest.expected:9` prints `mcGetInfo(0): 0, ... format 0`; hardware gives -2.
  - `mctestold.expected:9` prints `free 0, format 1`. The old-protocol libmc derives "formatted" from result != -2 (`ee/rpc/memorycard/src/libmc.c:260`), so an unformatted card is reported as formatted.

**(b) Directories never shrink on mcman.**
- Deleting only clears the EXISTS bit, and `mcman_getentspace` returns `mfe.length & 1` plus one per freed slot (`main.c:1754-1790`).
- The HLE recomputes from the folder: `memcard.cpp:300-313` and `get_ent_space` at `:882-887`.
- After mctest deletes `delete.me` and makes and removes `sub`, mcman's answers are ent space 2 and free 7990. `mctest.expected:62/:75` say 0 and 7991.
- This is per the mcserv reviewer's trace of mcman. I checked the getentspace line but did not re-trace the whole sequence.

**Fix:**
- (a) Set `seen = false` in `unformat()`.
- (b) Keep a per-directory high-water entry count for the run, or record the deviation in DECISIONS.
- Regenerate the three files and record in DECISIONS how each line was derived.
- Better: cross-check mctest against Play!'s MCSERV HLE as an independent second implementation, the way doomdemo.ps2.expected was done. Otherwise label the files as regression locks.

### S4. A write that fills the card grows the file in the HLE; mcman leaves the entry length unchanged.

- Recomp, `memcard.cpp:676-710`: writes what fits, advances the position, then answers -3 and closes the handle (the size sticks).
- ps2sdk, `iop/memorycard/mcman/src/ps2mc_fio.c` mcman_write2: on fatWseek failure it returns `sceMcResFullDevice` before `mcman_close2`, the only place that sets `fse1->length`.
- Fix: on the -3 path, truncate back to the size the file had before the call.

### S5. Loadfile table: an embedded padman/sio2man IRX (SifExecModuleBuffer) is not recognised, and ps2sdk's mcman-2000.irx is missing.

- `platforms/ps2/src/iop/loadfile.cpp:67-72`: the sio2man / padman / xpadman entries have `irx = {nullptr, nullptr}`.
  - ps2sdk has `IRX_ID("padman", 3, 6)` (`iop/input/padman/src/freepad.c:30`, built as XPADMAN) and `IRX_ID("sio2man", 3, 17)` (`iop/sio/sio2man/src/sio2man.c:28`).
  - Homebrew that bin2c-embeds them gets KE_ERROR and no pad server. That is the common modern pattern; audsrv/freesd already handle it this way.
- `loadfile.cpp:79-82`: no "MCMAN-2000.IRX" (`iop/memorycard/mcman-2000/Makefile`, `IOP_BIN ?= mcman-2000.irx`). The `files[6]` array is full and needs to grow.
- Fix: add the irx names `"sio2man"` and, on the xpadman row, `"padman"`; add the mcman-2000 file name; add a loadfile unit test for each.

### S6. padman SET_MMODE ignores mode changes while locked.

- Recomp, `platforms/ps2/src/iop/padman.cpp:266`: `if (!p->locked || lock == 2)`.
- ps2sdk, `iop/input/padman/src/padMiscFuncs.c:105-125`:
  - padSetMainMode stores mode and lock unconditionally and runs TASK_SET_MAIN_MODE. The lock is sent to the pad and locks the physical ANALOG button only.
  - It returns 0 when `mode >= numModes` or while busy; recomp returns 1.
- Uncertain: rom0:PADMAN (old protocol) cannot be checked, so this is certain for XPADMAN/freepad only.
- Fix: always apply the mode and return 0 for mode >= 2. Keep `locked` for padInfoMode reporting only.

### S7. DECISIONS #57 claims more audsrv fidelity than the code has.

The "available/queued/wait answers match" claim is wrong in several ways:
- **Drain rate (`audio_out.cpp:86-106`).** recomp advances an exact rational phase. `iop/sound/audsrv/src/upsamplers.c` advances a fixed step per 512-frame block: 44100 Hz consumes 470 frames per block (exact would be 470.4), 22050 Hz 235 (235.2). The IOP drains 0.08-0.5% slower, so a producer paced at exactly 44.1 kHz slowly fills the ring on hardware but not in recomp.
- **Prefill split (`audio_out.cpp:65`).** Reversed for formats where 5*feed is not a multiple of 4. The IOP sets `readpos = (feed*5) & ~3` as the *available* amount. Off by 2 bytes, e.g. at 11025/8/mono.
- **Callback in flight (`audsrv.cpp:152-153`).** recomp drops the callback; ps2sdk `rpc_client.c` waits on `rpc_sema` and then always sends it.
- **Ring behaviour.** The IOP's `available()` returns 0 both when the ring is empty and when it is exactly full. On underrun the IOP keeps playing stale bytes. `quit` never clears `initialized`.
- **CDDA codes.** Without a disc, `play_cd` and `play_sectors` return +1 and `get_numtracks` returns -5; recomp returns -6 for everything (`audsrv.cpp:270`).

Most of these are reasonable cleanups. Either model them, or reword #57 to "same RPC surface, cleaner ring model, long-run drain rate differs by design".

### S8. The audio-live exception (#63) is factually OK today, but its rule cannot see the code that produces the sound, and the approved build is not traceable.

**Checked, supports the exception:**
- audtone's deterministic WAV at a6025f7 (commit message) and at HEAD (`docs/m4-results.md`) is the same: `d9d492ec...4ebc65`.
- `git diff a6025f7 4cc7150` is empty for audsrv.cpp, sif.cpp, events.cpp, audio_out.cpp, audio_live.cpp and audio.h. So the samples heard are those of the current build.

**Problems with the rule:**
- The scope (`tools/m4-gate.py:66-68`) is only audio_live.cpp, audio_out.cpp, audio.h and audtone.elf. A later change to audsrv.cpp, sif.cpp, events, the timer or the emitter could change what is heard without making the approval stale.
- The dirty flag is ignored for this row.
- The row's commit is "inferred": the zip is from 20:15 and a6025f7 was committed at 20:15:43, so the build most likely came from the uncommitted tree.
- B1 above changes the audible output of audtone anyway, so the approval must be redone after the fix.

**Fix:**
- Widen the scope to include `platforms/ps2/src/iop/audsrv.cpp`, `sif.cpp` and `events.cpp`.
- Require HEAD's deterministic audtone WAV sha256 to equal one recorded in the audio-live row.
- Re-approve once by ear from the combined m4-win package. check-all.ps1 already plays it and asks the question, so this costs about 64 s of listening in the same round trip.

### S9. Product claims the evidence does not support. These are product gaps: the gate text itself is satisfied.

- **"Playable" Doom.** TARGETS.md row 5 calls doom.elf "(real clock, playable)" and docs/doom-baseline.md:146 mentions "window + waveOut". But the runtime is always headless: `runtime/src/main_stub.cpp:187-188` says "Always headless at M0", and there is no window code in runtime/ or platforms/ (grepped CreateWindow / SDL / StretchDIBits). Doom can only be seen through `--dump-dir` PNGs.
- **No pacing.** There is no real-time pacing except when waveOut blocks (`main_stub.cpp:21`). doom.elf's game speed is emulation speed: 600 fields took 11.9 s translated, about 50 fields/s here.
- **Doom has no sound** (FEATURE_SOUND off).
- **XInput is untested** (m4-windows.tsv pad row).
- **Live underruns are not measured.** "Audio without underruns" is measured on the virtual clock only, where an underrun is a property of the guest. Host device starvation in the live path (a slower-than-real-time run, or a gap) is not detected or counted; `audio_live.cpp` has no counter. The live check only requires 55-90 s of wall time.
- **Keyboard input is global.** It is read "regardless of focus" (DECISIONS #54), so keystrokes typed into other applications drive the game.

**Fix:** reword TARGETS row 5 ("doom.elf: real clock, boots to the menu headless; interactive play needs the M6 window"). Record these as explicit M6 items: window, pacing, focus-gated input, live underrun counter, XInput on a real pad.

---

## Notes

**N1. Cost of 3069d9c (measured).**
- doomdemo translated, 6000 fields, wall time: old (22fd89e) 92.9 / 77.4 / 107.0 s, new (158b12b) 78.2 / 96.1 / 83.1 / 90.5 / 88.7 / 88.3 s. Load average was 6-7 from other sessions, so there is no regression visible within the noise. #61's "91 s vs 81 s" is not reproducible; the gate itself recorded 81.6 s.
- Coverage: 99.9987% -> 99.9982%. Interpreted cycles 342,437 -> 478,589; interp_entries 37 -> 272.
- Profile rounds 2 -> 4; build time 381 -> 412 s.
- `.text` 10.60 -> 12.76 MB (+20%): every store, including RAM fast-path stores, now reloads `ctx->cycles` and `next_event`.
- Final state `ce56892e...` and stdout are identical old vs new.
- Idea: move the clock part of the check into the MMIO slow path (a flag returned by `mem_write*`) to recover the code size.

**N2. No livelock in RECOMP_BLOCK_GUARD (checked).**
- `events_service` always leaves `next_event > cycles` (`events.cpp:72-79`).
- A handover interprets at least one unit (`dispatch.cpp:58-68`).
- A masked interrupt is not rescheduled, so it causes no performance cliff.
- `pending` matches the interpreter: `cyc_after` for plain instructions, `cyc_all` in delay slots and likely slots (`interp.cpp:1373,1403`), `cyc_t` for BC0x.
- MmioClock is RAII, and nothing longjmps or throws.
- The ZRET fix matches a per-tick model: a Python transcription of the new `counter_advance` against a naive model gave 0 mismatches over the tested COMP and start values. Whether hardware's period is COMP or COMP+1 is not settled against PS2Tek.

**N3. Weakened unit-test patterns (emitter).**
- 3069d9c's edits to `cop1_test.cpp:1503-1504`, `vu0_macro_test.cpp:1071-1072` and `emit_test.cpp:341-342,423,452` cut the patterns before the `pending` argument. The intent is kept, and the golden (`tests/golden/emit/hello_main.cpp.golden`) does pin the values; I hand-checked them, they were not regenerated blindly.
- No test pins `pending` for a BC0x branch or a likely slot.
- `pending = 0` is a default argument on every `rt::mem_*` (`runtime/include/recomp/mem.h`), so a future emitter call site that forgets it compiles silently. Give emitted code an overload without the default.
- Stale comment: `platforms/ps2/include/ps2/events.h:13-14` still says "an interrupt lands at a different instruction in the two modes".

**N4. Audio test strength.**
- e2e_audio checks only non-silence (RMS > 0.05), run-to-run and mode-to-mode equality, and the underrun line. No WAV sha256 is pinned anywhere, and nothing checks that the audio is the right audio.
- I checked independently: playwav's and playwav2's dumps are exactly the zero-order-hold upsample of song_22k.wav (minus its first frame, `fseek 0x30`). There are 0 mismatching frames out of 186882 and 187906, at a start of frame 2558 and phase 4000/48000 (`scratchpad/review/scripts/wavfine.py`).
- Adding that comparison to `audio.cmake` would turn the audio test into an independent check. It is cheap: about 1 s of Python.

**N5. legal-scan exclusion is wider than it needs to be.**
- `tools/legal-scan.sh` check 2 skips every signature pattern (SCPH, "PlayStation 2 BIOS", OSDSYS, ROMVER) for `tests/elf/bin/doom/*.elf`, as for samples and gsKit.
- Every excluded ELF contains only `ROMVER` (grepped all of tests/elf/bin/doom and samples).
- Exempt only ROMVER, and keep the strong signatures (SCPH, the BIOS string, OSDSYS) active everywhere.

**N6. Licensing (Q13 and others).**
- Q13 is reasonable for private test use. Note that `out/doom-win.zip` (doom.exe = translated GPL-2 code plus the all-rights-reserved runtime, freedoom2.wad, Freedoom COPYING/CREDITS) has already left the Linux box for the Windows PC. That stays within the developer's own machines, but the zip carries no GPL-2 text or source offer.
- The LGPL audsrv embedded in test ELFs, the Freedoom pinning (sha256 zip + wad, optional PGP) and the ps2dev.icn placeholder (own text, 15 lines) are recorded correctly in LICENSES.md and TARGETS.md.
- The doomgeneric archive sha256 was "recorded at first fetch" (trust on first use). GitHub archive tarballs have changed bytes before, so a future fetch can fail. Consider a fallback to a git checkout of e257a095 plus `git archive`.

**N7. Gate prerequisites.** "One command on a clean checkout" (#63) also needs `tools/doom-fetch.sh` and `make oracle-image` first.
- doom-gate.sh exits on a missing WAD.
- Under `set -eu`, `docker image inspect` on a missing recomp-oracle image ends the script.
- docs/doom-gate.md:133-134 documents both as "once". Either have m4-gate.sh check them up front with a clear message, or say so in #63.

**N8. Windows staleness scope leaves out `tools/`.** The check.ps1 scripts are generated from `tools/m4-gate.py` and `doom-gate.py`, so a weakened check script never makes a recorded OK stale. Add `tools/m4-gate.py` and `tools/doom-gate.py` to each check's scope, or the sha256 of the check.ps1 to the record.

**N9. The state hash omits HLE server state.**
- Items PAD1, AUD1 and MC01 hash inputs and outputs: the script bytes, the emitted audio, and the card tree. They do not hash the servers' internal state: the audsrv ring and positions, volume and format, the mc handles and cwd, the padman mode and lock, deferred SIF replies.
- Divergence there shows up only once it reaches the guest. This predates M4 but grows with it.
- Determinism otherwise looks sound: no host paths, times or directory order enter the hash (listings are byte-sorted and the RTC is fixed).
- `.gitattributes` forces LF on .pad and .expected, so Windows checkouts hash the same script bytes. A CRLF script would parse the same but hash differently; that is by design in #54.

**N10. Smaller memcard deviations (mcserv review, read on both sides, not run).**
- Before any mcGetInfo, an operation under XMCMAN answers -1; mcman's probePS2Card2 gives -13 (DECISIONS #58's wording).
- `?` at the end of a name (`memcard.cpp:366-378`) does not match the way mcman_checkdirpath does: "AB??" matches "AB" on mcman.
- Renaming an entry to its own name succeeds in the HLE (`:787-793`); mcman answers -4.
- Delete checks W permission (`:850`); mcman skips that check while PS1CardFlag is set, which is the default.
- DECISIONS #58 says "deleting something open is -5 (mcman would allow it)". mcman also refuses an open file (McSetDirEntryState); only the open-directory case is a deviation.
- Windows host safety, uncertain:
  - 8.3 short names ("BASLUS~1") pass the name check and can alias another file.
  - Non-ASCII case folding is not covered.
  - `CONIN$` / `CONOUT$` are not rejected.
  - Whether mingw's `fs::remove_all` follows NTFS junctions in `wipe()` is unverified.
- `mctestold` (the old protocol) runs in interp mode only.

**N11. Smaller pad and audsrv notes.**
- padman MODVER is 0x0104; freepad is 0x0306, and nothing checks it.
- `actData` is zero, and `lock` starts at 2 instead of 0.
- The 8-bit audio conversion differs by up to 127 LSB from audsrv's own expression; this is already stated in #57.

## Checked and found correct (summary)

**audsrv:**
- RPC numbers 0x00-0x1D, the error codes and their signs, and the 17-entry format table.
- Ring of 10 feeds; `play_audio` returns min(n, available).
- wait_audio and threshold limits; callback bind and call packets.

**padman:**
- padButtonStatus layout: ok, mode, active-low btns, then RX RY LX LY. The sticks are not swapped.
- Pressure order R L U D, triangle circle cross square, L1 R1 L2 R2.
- Mode ids 0x41 / 0x73 / 0x79; both protocols' pad areas and reply words.
- padscript.expected re-derived by hand from padscript.pad (buttons, sticks, pressure bytes): it matches.

**mcserv:**
- Both function tables; the mcInit detection path (FLUSH(-1) -> -5, INIT 0xFE -> 0, versions 0x208/0x20B).
- mcEndParam / mcTable / DateTime layouts.
- Reporting size1 = size2 = 0 on reads is safe: libmc copies only size1/size2 bytes.
- The 8001-cluster free-space formula: 8000 on an empty card, 7989 after the mctest writes.
- The getdir root skipping "." and "..", handle limit 3, and the ioerrcode map.
- No path escape from the card folder.

**Gates:**
- m4-gate rows require `Passed` for each M4 test, `RECOMP_CHECK_OK` and exit 0 in the check log, and the recomp sha256 and commit to match.
- Missing facts mean FAIL; `--allow-dirty` is never a pass.
- The Windows staleness check (ancestor of HEAD + scope diff + clean package) gives the expected STALE for pad / audio / memcard today.
- The doom-gate policy rows P1, P2, P3 and P5 are strict, and frames.tsv has no tolerances.
- doomdemo.ps2.expected is Play!'s output, an independent reference.
- clockmodes.expected is derived from the timer and COP0 semantics.
