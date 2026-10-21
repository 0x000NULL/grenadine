# M4 gate results

Written by `tools/m4-gate.sh` (copy of runs/m4-gate/summary.md). How the rows are decided: DECISIONS #63; Windows results: docs/m4-windows.tsv.

- checkout: commit `2be82b8154372a8485d0e381099942dc5ea5a1f0`, dirty: yes (5 paths) -> **not gating**
- recomp: `/work/build/t7/linux-release/recomp` sha256 `751c4e3a2446824492bc1c4e890a8c23da8138f70dacec1af2ef00b0d6ba1c4b`; ctest's `/work/build/t7/linux-check/recomp` sha256 `9c3904830878063bc6a042f6f95d5b0fb5de73c72525d76f4f172276b8dbd7ce`
- run: 2026-10-20T16:45:38-07:00, BUILD_DIR build/t7, options: --allow-dirty --check-log runs/m4-gate/check-run2.log --reuse-doom
- Linux rows: 65, 0 not PASS; Windows checks: pad STALE, audio STALE, audio-live OK, memcard STALE, doom OK

| item | check | result | detail |
|---|---|---|---|
| 0 | checkout clean and unchanged during the run | NOT GATING | HEAD 2be82b815437 at start 2be82b815437; dirty at start: yes (5 paths), at end: yes (5 paths) (--allow-dirty: the verdict is FAIL whatever the other rows say) |
| 1 | make check provenance == this gate (HEAD, dirty, recomp sha256 of linux-release and linux-check) | PASS | log runs/m4-gate/check-run2.log: commit 2be82b815437, dirty yes (5 paths), recomp 751c4e3a24468244, check 9c3904830878063b (reused with --check-log) |
| 1 | make check -> RECOMP_CHECK_OK | PASS | RECOMP_CHECK_OK; 100% tests passed, 0 tests failed out of 20; SSIM_TEST_OK True, LEGAL_OK True, exit 0, 240 s |
| 1 | ctest e2e_pad_script_interp | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 1 | ctest e2e_pad_script_translated | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 1 | ctest e2e_audio | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 1 | ctest e2e_memcard_interp | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 1 | ctest e2e_memcard_translated | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 1 | ctest e2e_clock_modes | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 1 | ctest samples_gate | PASS | make check: Passed; gate re-run (ctest -R): Passed |
| 2 | M4.1 padscript (own, libpad) interp: stdout == script-derived .expected, 2 runs | PASS | pass True, deterministic True (240 frame records), stdout == .expected True, exits 0 0, final state d049db6d2f807ba6 |
| 2 | M4.1 padscript (own, libpad) translated: stdout == script-derived .expected, 2 runs | PASS | pass True, deterministic True (240 frame records), stdout == .expected True, exits 0 0, final state d049db6d2f807ba6, coverage 99.97% |
| 2 | M4.1 pad (ps2sdk rpc/pad, PADMAN old protocol) samples gate row, 3 runs | PASS | pass True, deterministic True (120 frame records), stdout == .expected True, exits 0 0 0, final state 42885548618b791e |
| 2 | M4.1 padx (ps2sdk rpc/padx, XPADMAN) samples gate row, 3 runs | PASS | pass True, deterministic True (180 frame records), stdout == .expected True, exits 0 0 0, final state 1ee34b34ff2e41c0 |
| 2 | samples gate >= FLOOR | PASS | 20/20 pass, FLOOR 20 |
| 2 | M4.1 script determinism | PASS | padscript.pad sha256 3e3840ea420fa01e is state-hash item PAD1 of every frame record; hash.json identical across runs in each mode (240 records); final state interp d049db6d2f807ba6 == translated d049db6d2f807ba6 |
| 3 | M4.2 audtone interp samples row (2 runs) | PASS | pass True, deterministic True (3832 frame records), stdout == .expected True, exits 0 0, final state 69d30f767b0b9c0b |
| 3 | M4.2 audtone translated samples row (2 runs) | PASS | pass True, deterministic True (3832 frame records), stdout == .expected True, exits 0 0, final state 69d30f767b0b9c0b, coverage 99.99% |
| 3 | M4.2 audtone WAV: one sha256 over 2 runs x 2 modes, RMS > 0.05, underruns 0, >= 60 s | PASS | sha256 d9d492ec7f7970eea8862a123583583086427882cc958e97a81f36561f4ebc65 (1 distinct over 4 dumps), 63.947 s, rms 0.3530, underruns 0 in 4/4 runs; recomp: audio: 5995 periods of 512 frames at 48000 Hz (63.947 s), underruns 0, wav /work/build/t7/linux-check/e2e/audio/work/interp/audtone/runs/run1/audio.wav |
| 3 | M4.2 playwav interp samples row (2 runs) | PASS | pass True, deterministic True (236 frame records), stdout == .expected True, exits 0 0, final state 3aac67c430465f5f |
| 3 | M4.2 playwav translated samples row (2 runs) | PASS | pass True, deterministic True (236 frame records), stdout == .expected True, exits 0 0, final state 3aac67c430465f5f, coverage 99.04% |
| 3 | M4.2 playwav WAV: one sha256 over 2 runs x 2 modes, RMS > 0.05, underruns 0 | PASS | sha256 0780d7974238b8f162f4646870b284e32b4f62ac207393d9c416f35c2c0b57dc (1 distinct over 4 dumps), 3.947 s, rms 0.3418, underruns 0 in 4/4 runs; recomp: audio: 370 periods of 512 frames at 48000 Hz (3.947 s), underruns 0, wav /work/build/t7/linux-check/e2e/audio/work/interp/playwav/runs/run1/audio.wav |
| 3 | M4.2 playwav2 interp samples row (2 runs) | PASS | pass True, deterministic True (239 frame records), stdout == .expected True, exits 0 0, final state d30d6b46ddc65673 |
| 3 | M4.2 playwav2 translated samples row (2 runs) | PASS | pass True, deterministic True (239 frame records), stdout == .expected True, exits 0 0, final state d30d6b46ddc65673, coverage 99.06% |
| 3 | M4.2 playwav2 WAV: one sha256 over 2 runs x 2 modes, RMS > 0.05, underruns 0 | PASS | sha256 ccb1129661303b53875b1ea6ed64e2824cf9d0df9ef39389a701faa6d3995022 (1 distinct over 4 dumps), 3.968 s, rms 0.3418, underruns 0 in 4/4 runs; recomp: audio: 372 periods of 512 frames at 48000 Hz (3.968 s), underruns 0, wav /work/build/t7/linux-check/e2e/audio/work/interp/playwav2/runs/run1/audio.wav |
| 4 | M4.3 mctest (XMCSERV) interp: write/list/read back byte-exact on a fresh card, 2 runs | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0, final state af864c81b6661c1e |
| 4 | M4.3 mctest (XMCSERV) translated: write/list/read back byte-exact on a fresh card, 2 runs | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0, final state af864c81b6661c1e, coverage 99.55% |
| 4 | M4.3 mctestold (old MCSERV) interp: write/list/read back byte-exact on a fresh card, 2 runs | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0, final state 03499024e2695bdb |
| 4 | M4.3 mc_example (ps2sdk rpc/memorycard) samples gate row | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0 0, final state 215bd922cdc74c30 |
| 4 | M4.3 persistence interp (gate re-run): run 1 == mctest.expected, run 2 reads the save back == mctest_run2.expected, host files sha256 | PASS | rc 0/0, stdout True/True; mc0/RECOMP-MCTEST/icon.sys 964 B ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5000 B 5456172ec85b9a8a |
| 4 | M4.3 e2e_memcard_interp card folder on the host | PASS | mc0/RECOMP-MCTEST/icon.sys ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5456172ec85b9a8a |
| 4 | M4.3 persistence translated (gate re-run): run 1 == mctest.expected, run 2 reads the save back == mctest_run2.expected, host files sha256 | PASS | rc 0/0, stdout True/True; mc0/RECOMP-MCTEST/icon.sys 964 B ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5000 B 5456172ec85b9a8a |
| 4 | M4.3 e2e_memcard_translated card folder on the host | PASS | mc0/RECOMP-MCTEST/icon.sys ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5456172ec85b9a8a |
| 5 | Doom gate provenance == this gate (HEAD, dirty, recomp sha256) | PASS | commit 2be82b815437, dirty yes (5 paths), recomp 751c4e3a24468244 (reused with --reuse-doom) |
| 5 | tools/doom-gate.sh (default: strict state) -> DOOM_GATE_OK | PASS | DOOM_GATE_OK; strict-state on; doom-gate.sh exit  |
| 5 | doom-gate: P3 committed references consistent | PASS | doomdemo.ps2.expected vs doomdemo.expected: 2702 frames, CRC differs exactly on the listed frames; frames.tsv: 3 native-unstable, 22 ps2-layout; addrdep [1256, 1807, 2111] all native-unstable |
| 5 | doom-gate: P0 native build == doomdemo.expected (ASLR off, 2 runs) | PASS | DOOM_NATIVE_OK |
| 5 | doom-gate: P0 native frames that vary under ASLR are native-unstable rows | PASS | this run's ASLR runs: [1256, 1807, 2111] |
| 5 | doom-gate: P4 Play! == PS2 reference | PASS | 2703 DG lines, identical |
| 5 | doom-gate: doomdemo interp exit | PASS | rc 0, 359.6 s |
| 5 | doom-gate: P1 doomdemo interp == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| 5 | doom-gate: P2 doomdemo interp DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| 5 | doom-gate: P2 doomdemo interp frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| 5 | doom-gate: P2 doomdemo interp CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| 5 | doom-gate: doomdemo translated exit | PASS | rc 0, 81.6 s |
| 5 | doom-gate: P1 doomdemo translated == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| 5 | doom-gate: P2 doomdemo translated DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| 5 | doom-gate: P2 doomdemo translated frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| 5 | doom-gate: P2 doomdemo translated CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| 5 | doom-gate: P5 doomdemo interp == translated | PASS | stdout identical: True; final state ce56892e73386b83 / ce56892e73386b83 |
| 5 | doom-gate: P5 doomdemo translated coverage >= 99% | PASS | 26651837908 / 26652316497 = 99.9982% |
| 5 | doom-gate: P6 doom interp boots and runs 600 fields | PASS | rc 0, 37.4 s |
| 5 | doom-gate: P6 doom translated boots and runs 600 fields | PASS | rc 0, 11.9 s |
| 5 | doom-gate: P6 doom translated coverage >= 99% | PASS | 99.9901% |
| 5 | doom-gate: P6 doom interp == translated (stdout, pictures 300,400,600) | PASS | stdout identical: True; pictures identical: True |
| 5 | doom-gate: P6 doom main menu open at field 400 (golden picture) | PASS | decoded-pixel sha256 d309c41294b8622c, golden d309c41294b8622c |
| 5 | doom-gate: P6 doom interp == translated final state (--strict-state) | PASS | 0641ec65140816cf / 0641ec65140816cf |
| 6 | interp == translated final state: padscript | PASS | d049db6d2f807ba6 / d049db6d2f807ba6 (e2e_pad_script_{interp,translated}) |
| 6 | interp == translated final state: audtone | PASS | 69d30f767b0b9c0b / 69d30f767b0b9c0b (e2e_audio) |
| 6 | interp == translated final state: playwav | PASS | 3aac67c430465f5f / 3aac67c430465f5f (e2e_audio) |
| 6 | interp == translated final state: playwav2 | PASS | d30d6b46ddc65673 / d30d6b46ddc65673 (e2e_audio) |
| 6 | interp == translated final state: mctest | PASS | af864c81b6661c1e / af864c81b6661c1e (e2e_memcard_{interp,translated}) |
| 6 | interp == translated final state: clockmodes | PASS | f214317b567fd63d / f214317b567fd63d (e2e_clock_modes (one build; hash.json equal apart from "mode": True)) |
| 6 | interp == translated final state: doomdemo | PASS | ce56892e73386b83 / ce56892e73386b83 (doom gate runs/doom-gate/doomdemo-{interp,translated}) |
| 6 | interp == translated final state: doom | PASS | 0641ec65140816cf / 0641ec65140816cf (doom gate runs/doom-gate/doom-{interp,translated}) |
| 7 | Windows pad (m41-pad-check.zip) | STALE | recorded M41_WIN_OK on 2026-10-19 by a run on the Windows PC; package sha256 9b5ec8e48308ad2266b442bfdea5d118c74ef5d3dad634f594220513889d7ec7; built at 1404905; 35 product/input paths changed since (commits 6136b2d 8226d61 efcc125); runtime ABI 7 -> 8; package built from a dirty or untraced tree (dirty: unknown); check.ps1 names 1404905; scripted stdout fc /b identical; live_none/live_cross/live_start_lup OK in an interactive desktop session (steps run by hand with a focus check before each key press); XInput untested: no controller present |
| 7 | Windows audio (m42-audio-check.zip) | STALE | recorded M42_WIN_OK on 2026-10-19 by a run on the Windows PC; package sha256 57fc132b92f7d70d8f4f18a70572fe927d8fb70827f05bd2a45ecc417b0ac0bb; built at efcc125; 27 product/input paths changed since (commits 6136b2d 8226d61); runtime ABI 7 -> 8; package built from a dirty or untraced tree (dirty: unknown); deterministic: stdout fc /b identical, WAV sha256 == Linux, 0 underruns; live run exit 0; commit inferred (zip 2026-10-19 20:15, efcc125 committed 20:15:43) |
| 7 | Windows audio-live (m42-audio-check.zip) | OK | recorded APPROVED on 2026-10-20 by ear; package sha256 57fc132b92f7d70d8f4f18a70572fe927d8fb70827f05bd2a45ecc417b0ac0bb; built at efcc125; no product/input change since; dirty flag unknown not used: a by-ear approval carries while its scope is unchanged; test 2, waveOut ~64 s sweep: "Audio sounds good from recomp" (DECISIONS #59) |
| 7 | Windows memcard (m43-memcard-check.zip) | STALE | recorded M43_WIN_OK on 2026-10-19 by a run on the Windows PC; package sha256 7440a51d434c0684e490b6b299151a694412747ada77b3b432551507b111f01b; built at 8226d61; 10 product/input paths changed since (commits 6136b2d); runtime ABI 7 -> 8; package built from a dirty or untraced tree (dirty: unknown); run1/run2 stdout identical, exe-relative memcard files sha256 == Linux; commit inferred (zip 2026-10-19 21:24, 8226d61 committed 21:16) |
| 7 | Windows doom (doom-win.zip) | OK | recorded DOOM_WIN_OK on 2026-10-20 by a run on the Windows PC; package sha256 a5208d3368d0b350790b223b4110ffbbb4fb8e100e21854019d2cb222e0ad82f; built at 4262e53; no product/input change since; clean clone of 4262e53, recomp sha256 751c4e3a...; doomdemo translated and --no-translate 2703 DG lines == Linux, hash.json == Linux; doom.exe stdout and hash.json == Linux; field-400 main menu checked by eye |
| 8 | tools/legal-scan.sh on the tree -> LEGAL_OK | PASS | LEGAL_OK |

M4_LINUX_OK

Not OK: Windows rows not current+OK: pad STALE, audio STALE, memcard STALE; dirty checkout (--allow-dirty): not gating

M4_GATE_FAIL
