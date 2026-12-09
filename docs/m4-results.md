# M4 gate results

Written by `tools/m4-gate.sh` (copy of runs/m4-gate/summary.md). How the rows are decided: DECISIONS #63; Windows results: docs/m4-windows.tsv.

- checkout: commit `862bd80ca92ca1c0513645d4b73e9f5d30911bab`, dirty: no
- recomp: `/work/build/c4262/linux-release/recomp` sha256 `2aa620a2fdb119eb7585bcac8e2402edd4fa2c6b5018352daad419cb0040c416`; ctest's `/work/build/c4262/linux-check/recomp` sha256 `53e15332c58f4506f32803686912a6840150471fb856982b5367611c13ade910`
- run: 2026-10-21T15:01:43-07:00, BUILD_DIR build/c4262, options: none
- Linux rows: 67, 0 not PASS; Windows checks: pad OK, audio OK, audio-live OK, memcard OK, doom OK

| item | check | result | detail |
|---|---|---|---|
| 0 | checkout clean and unchanged during the run | PASS | HEAD 862bd80ca92c at start 862bd80ca92c; dirty at start: no, at end: no |
| 1 | make check provenance == this gate (HEAD, dirty, recomp sha256 of linux-release and linux-check) | PASS | log runs/m4-gate/check.log: commit 862bd80ca92c, dirty no, recomp 2aa620a2fdb119eb, check 53e15332c58f4506 |
| 1 | make check -> RECOMP_CHECK_OK | PASS | RECOMP_CHECK_OK; 100% tests passed, 0 tests failed out of 21; SSIM_TEST_OK True, LEGAL_OK True, exit 0, 255 s |
| 1 | ctest e2e_pad_script_interp | PASS | make check: Passed |
| 1 | ctest e2e_pad_script_translated | PASS | make check: Passed |
| 1 | ctest e2e_audio | PASS | make check: Passed |
| 1 | ctest e2e_memcard_interp | PASS | make check: Passed |
| 1 | ctest e2e_memcard_translated | PASS | make check: Passed |
| 1 | ctest e2e_clock_modes | PASS | make check: Passed |
| 1 | ctest samples_gate | PASS | make check: Passed |
| 2 | M4.1 padscript (own, libpad) interp: stdout == script-derived .expected, 2 runs | PASS | pass True, deterministic True (240 frame records), stdout == .expected True, exits 0 0, final state d049db6d2f807ba6 |
| 2 | M4.1 padscript (own, libpad) translated: stdout == script-derived .expected, 2 runs | PASS | pass True, deterministic True (240 frame records), stdout == .expected True, exits 0 0, final state d049db6d2f807ba6, coverage 99.97% |
| 2 | M4.1 pad (ps2sdk rpc/pad, PADMAN old protocol) samples gate row, 3 runs | PASS | pass True, deterministic True (120 frame records), stdout == .expected True, exits 0 0 0, final state 42885548618b791e |
| 2 | M4.1 padx (ps2sdk rpc/padx, XPADMAN) samples gate row, 3 runs | PASS | pass True, deterministic True (180 frame records), stdout == .expected True, exits 0 0 0, final state 7420a77977e0fcf9 |
| 2 | samples gate >= FLOOR | PASS | 20/20 pass, FLOOR 20 |
| 2 | M4.1 script determinism | PASS | padscript.pad sha256 3e3840ea420fa01e is state-hash item PAD1 of every frame record; hash.json identical across runs in each mode (240 records); final state interp d049db6d2f807ba6 == translated d049db6d2f807ba6 |
| 3 | M4.2 audtone interp samples row (2 runs) | PASS | pass True, deterministic True (4069 frame records), stdout == .expected True, exits 0 0, final state d03b10e8722bda69 |
| 3 | M4.2 audtone translated samples row (2 runs) | PASS | pass True, deterministic True (4069 frame records), stdout == .expected True, exits 0 0, final state d03b10e8722bda69, coverage 99.99% |
| 3 | M4.2 audtone WAV: one sha256 over 2 runs x 2 modes, RMS > 0.05, underruns 0, >= 60 s | PASS | sha256 edcc5a6e2b5d4a6cd52e45347a42288b750f25d38b49e15722fbf69a3879b1f6 (1 distinct over 4 dumps), 67.893 s, rms 0.3430, underruns 0 in 4/4 runs; recomp: audio: 6365 periods of 512 frames at 48000 Hz (67.893 s), underruns 0, wav /work/build/c4262/linux-check/e2e/audio/work/interp/audtone/runs/run1/audio.wav |
| 3 | M4.2 playwav interp samples row (2 runs) | PASS | pass True, deterministic True (236 frame records), stdout == .expected True, exits 0 0, final state 3aac67c430465f5f |
| 3 | M4.2 playwav translated samples row (2 runs) | PASS | pass True, deterministic True (236 frame records), stdout == .expected True, exits 0 0, final state 3aac67c430465f5f, coverage 99.04% |
| 3 | M4.2 playwav WAV: one sha256 over 2 runs x 2 modes, RMS > 0.05, underruns 0 | PASS | sha256 0780d7974238b8f162f4646870b284e32b4f62ac207393d9c416f35c2c0b57dc (1 distinct over 4 dumps), 3.947 s, rms 0.3418, underruns 0 in 4/4 runs; recomp: audio: 370 periods of 512 frames at 48000 Hz (3.947 s), underruns 0, wav /work/build/c4262/linux-check/e2e/audio/work/interp/playwav/runs/run1/audio.wav |
| 3 | M4.2 playwav2 interp samples row (2 runs) | PASS | pass True, deterministic True (239 frame records), stdout == .expected True, exits 0 0, final state d30d6b46ddc65673 |
| 3 | M4.2 playwav2 translated samples row (2 runs) | PASS | pass True, deterministic True (239 frame records), stdout == .expected True, exits 0 0, final state d30d6b46ddc65673, coverage 99.06% |
| 3 | M4.2 playwav2 WAV: one sha256 over 2 runs x 2 modes, RMS > 0.05, underruns 0 | PASS | sha256 ccb1129661303b53875b1ea6ed64e2824cf9d0df9ef39389a701faa6d3995022 (1 distinct over 4 dumps), 3.968 s, rms 0.3418, underruns 0 in 4/4 runs; recomp: audio: 372 periods of 512 frames at 48000 Hz (3.968 s), underruns 0, wav /work/build/c4262/linux-check/e2e/audio/work/interp/playwav2/runs/run1/audio.wav |
| 4 | M4.3 mctest (XMCSERV) interp: write/list/read back byte-exact on a fresh card, 2 runs | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0, final state 746ab86e8de18c18 |
| 4 | M4.3 mctest (XMCSERV) translated: write/list/read back byte-exact on a fresh card, 2 runs | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0, final state 746ab86e8de18c18, coverage 99.55% |
| 4 | M4.3 mctestold (old MCSERV) interp: write/list/read back byte-exact on a fresh card, 2 runs | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0, final state 15f507fe105fd973 |
| 4 | M4.3 mc_example (ps2sdk rpc/memorycard) samples gate row | PASS | pass True, deterministic True (0 frame records), stdout == .expected True, exits 0 0 0, final state 215bd922cdc74c30 |
| 4 | M4.3 persistence interp (gate re-run): run 1 == mctest.expected, run 2 reads the save back == mctest_run2.expected, host files sha256 | PASS | rc 0/0, stdout True/True; mc0/RECOMP-MCTEST/icon.sys 964 B ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5000 B 5456172ec85b9a8a |
| 4 | M4.3 e2e_memcard_interp card folder on the host | PASS | mc0/RECOMP-MCTEST/icon.sys ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5456172ec85b9a8a |
| 4 | M4.3 persistence translated (gate re-run): run 1 == mctest.expected, run 2 reads the save back == mctest_run2.expected, host files sha256 | PASS | rc 0/0, stdout True/True; mc0/RECOMP-MCTEST/icon.sys 964 B ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5000 B 5456172ec85b9a8a |
| 4 | M4.3 e2e_memcard_translated card folder on the host | PASS | mc0/RECOMP-MCTEST/icon.sys ee6dd05646f3aeaf, mc0/RECOMP-MCTEST/save.dat 5456172ec85b9a8a |
| 5 | Doom gate provenance == this gate (HEAD, dirty, recomp sha256) | PASS | commit 862bd80ca92c, dirty no, recomp 2aa620a2fdb119eb |
| 5 | tools/doom-gate.sh (default: strict state) -> DOOM_GATE_OK | PASS | DOOM_GATE_OK; strict-state on; doom-gate.sh exit 0 |
| 5 | doom-gate: P3 committed references consistent | PASS | doomdemo.ps2.expected vs doomdemo.expected: 2702 frames, CRC differs exactly on the listed frames; frames.tsv: 3 native-unstable, 22 ps2-layout; addrdep [1256, 1807, 2111] all native-unstable |
| 5 | doom-gate: P0 native build == doomdemo.expected (ASLR off, 2 runs) | PASS | DOOM_NATIVE_OK |
| 5 | doom-gate: P0 native frames that vary under ASLR are native-unstable rows | PASS | this run's ASLR runs: [1256, 1807, 2111] |
| 5 | doom-gate: P4 Play! == PS2 reference | PASS | 2703 DG lines, identical |
| 5 | doom-gate: doomdemo interp exit | PASS | rc 0, 301.9 s |
| 5 | doom-gate: P1 doomdemo interp == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| 5 | doom-gate: P2 doomdemo interp DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| 5 | doom-gate: P2 doomdemo interp frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| 5 | doom-gate: P2 doomdemo interp CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| 5 | doom-gate: doomdemo translated exit | PASS | rc 0, 75.0 s |
| 5 | doom-gate: P1 doomdemo translated == PS2 reference (Play!), all lines | PASS | 2703 DG lines, 0 differ |
| 5 | doom-gate: P2 doomdemo translated DGEND == native | PASS | DGEND frames 2702 gametic 2664 map 3 state 0 leveltime 2664 kills 33 items 22 secrets 0 health 0 |
| 5 | doom-gate: P2 doomdemo translated frame/gametic sequence == native | PASS | 2702 frames, gametic of every frame equal |
| 5 | doom-gate: P2 doomdemo translated CRC == native outside doomdemo.frames.tsv | PASS | 2677 frames exact; 22 ps2-layout and 3 native-unstable frames compared with the PS2 reference only |
| 5 | doom-gate: P5 doomdemo interp == translated | PASS | stdout identical: True; final state ce56892e73386b83 / ce56892e73386b83 |
| 5 | doom-gate: P5 doomdemo translated coverage >= 99% | PASS | 26651837908 / 26652316497 = 99.9982% |
| 5 | doom-gate: P6 doom interp boots and runs 600 fields | PASS | rc 0, 32.8 s |
| 5 | doom-gate: P6 doom translated boots and runs 600 fields | PASS | rc 0, 14.6 s |
| 5 | doom-gate: P6 doom translated coverage >= 99% | PASS | 99.9901% |
| 5 | doom-gate: P6 doom interp == translated (stdout, pictures 300,400,600) | PASS | stdout identical: True; pictures identical: True |
| 5 | doom-gate: P6 doom main menu open at field 400 (golden picture) | PASS | decoded-pixel sha256 d309c41294b8622c, golden d309c41294b8622c |
| 5 | doom-gate: P6 doom interp == translated final state (--strict-state) | PASS | 0641ec65140816cf / 0641ec65140816cf |
| 5 | Doom gate ran in full: Play! (P4) and the native rebuild (P0) run and PASS, fresh builds, strict state | PASS | options: strict-state on, oracle run/cached, native re-run, build fresh |
| 6 | interp == translated final state: padscript | PASS | d049db6d2f807ba6 / d049db6d2f807ba6 (e2e_pad_script_{interp,translated}) |
| 6 | interp == translated final state: audtone | PASS | d03b10e8722bda69 / d03b10e8722bda69 (e2e_audio) |
| 6 | interp == translated final state: playwav | PASS | 3aac67c430465f5f / 3aac67c430465f5f (e2e_audio) |
| 6 | interp == translated final state: playwav2 | PASS | d30d6b46ddc65673 / d30d6b46ddc65673 (e2e_audio) |
| 6 | interp == translated final state: mctest | PASS | 746ab86e8de18c18 / 746ab86e8de18c18 (e2e_memcard_{interp,translated}) |
| 6 | interp == translated final state: clockmodes | PASS | 56cb31356fc799c3 / 56cb31356fc799c3 (e2e_clock_modes (one build; hash.json equal apart from "mode": True)) |
| 6 | interp == translated final state: doomdemo | PASS | ce56892e73386b83 / ce56892e73386b83 (doom gate runs/doom-gate/doomdemo-{interp,translated}) |
| 6 | interp == translated final state: doom | PASS | 0641ec65140816cf / 0641ec65140816cf (doom gate runs/doom-gate/doom-{interp,translated}) |
| 7 | Windows pad (pad.zip (m4-win.zip 1b9ad784...)) | OK | recorded M41_WIN_OK on 2026-10-21 by check-all.ps1 on the Windows PC, files checked separately; package sha256 49c0cf4c818b40396fce0e2105dd0e8963bbe8dceb5a706c68a8e50f6025a459; built at 85f0720; no product/input change since; reported: "the rest ran and passed" (RESULT lines on the console, not saved); file check: scripted stdout + hash.json == Linux; start: lines live_none 0000, live_cross 4000 (p ff), live_start_lup 0008 ly 00, live_unfocused 0000 (Z held while another window had focus): focus fix verified both ways (#67/#68); XInput untested (no controller) |
| 7 | Windows audio (audio.zip (m4-win.zip 1b9ad784...)) | OK | recorded M42_WIN_OK on 2026-10-21 by check-all.ps1 on the Windows PC, files checked separately; package sha256 e2e6ae652f648d04069d6b8fd266c992378a3c06dc57837bee7a6814eaa4992d; built at 85f0720; no product/input change since; reported: "the rest ran and passed"; file check: det.out == audtone.expected, det.hash.json == Linux, det.wav sha256 edcc5a6e...b1f6 == Linux reference (winref/audio/ref.tsv), live.out == expected |
| 7 | Windows audio-live (audio.zip (m4-win.zip 1b9ad784...)) | OK | recorded APPROVED on 2026-10-21 by ear on the Windows PC; package sha256 e2e6ae652f648d04069d6b8fd266c992378a3c06dc57837bee7a6814eaa4992d; built at 85f0720; no product/input change since; "the sound is fine": ~68 s audtone through waveOut incl. the half-volume segment (B1 fix); replaces #59 (#67) |
| 7 | Windows memcard (memcard.zip (m4-win.zip 1b9ad784...)) | OK | recorded M43_WIN_OK on 2026-10-21 by check-all.ps1 on the Windows PC, files checked separately; package sha256 1111f451f6463a373bdc0f0154f84bad8cc6efbca97c67e3bf860d75fbbd8b56; built at 85f0720; no product/input change since; reported: "the rest ran and passed"; file check: run1/run2 stdout + hash.json == Linux, card holds mc0\RECOMP-MCTEST\icon.sys and save.dat |
| 7 | Windows doom (doom.zip (m4-win.zip 1b9ad784...)) | OK | recorded DOOM_WIN_OK on 2026-10-21 by a run on the Windows PC (re-run under its lock); package sha256 a9f7622c16423901e0ddfa60725ed9c3e9aa320758c360a6b81d150d61936d2c; built at 85f0720; no product/input change since; doomdemo translated 93.7 s: 2703 DG lines == Linux, hash.json == Linux; doomdemo --no-translate 303.5 s: 2703 DG lines == Linux; doom translated 17.6 s: stdout + hash.json == Linux, field 400 main menu dumped. (A first run was stopped at DGFRAME 1601 in the silent interp pass.) |
| 8 | tools/legal-scan.sh on the tree -> LEGAL_OK | PASS | LEGAL_OK |

M4_LINUX_OK

M4_GATE_OK
