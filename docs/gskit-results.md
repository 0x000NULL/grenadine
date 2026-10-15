# gsKit SSIM gate results (M3.6d, final)

The full per-row summaries of one gate run per mode on the clean checkout of commit 666696a
(2026-10-14; recomp /work/build/t53/linux-release, `RECOMP_JOBS=2`, `--jobs 1`, Play! image
`sha256:c72fa59e57f92fe44f93319eef96b854c6ca4343116c2c5134d9ab641f3186f3`). Copied verbatim from `runs/gskit-gate/<mode>/summary.md` (written by
`tools/gskit-gate.py summary <mode>`). The commit shown is the parent of the commit that adds this
file; "dirty: no" means `git status --porcelain --ignore-submodules=dirty` was empty. Translated
coverage per row is in `runs/gskit-gate/translated/<name>/build.log`: 99.53% (coverflow) to 100%.
How to read the rows: docs/gskit-status.md. pixelperfect-rgba is a reported diagnostic, not
counted (gate=no, DECISIONS #47, QUESTIONS Q9).

## gsKit SSIM gate, mode interp

- recomp build: commit `666696a16903cb01511f942be624d81a893c57e2`, dirty: no, recomp sha256 `63d175dbfaf2f463e7d0e43ab4fc5adcaf2db4e79164eaad4583179a0073f021`

luma SSIM (gated), recomp frame N vs Play! frame N+offset over 120 frames from the first frame both have (offset = onset difference in [-3, +5], else +1, locked in tests/golden/gskit/offsets.tsv); pass = min >= 0.97. min_rgb = the mean of R, G and B SSIM, reported, not gated (every passing row with an RGB value is >= 0.97 there too).

| name | result | offset | frames_drawn | compared | below | min | mean | worst_frame | min_rgb | build | run | note |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| alpha | PASS | +1 | 125 | 120 | 0 | 0.997874 | 0.998074 | 28 | 0.997947 | 0 | 0 | stdout == Play! |
| atlas | PASS | +3 | 125 | 120 | 0 | 0.999976 | 0.999978 | 60 | 0.999883 | 0 | 0 | stdout == Play! |
| basic | PASS | +1 | 125 | 120 | 0 | 0.991769 | 0.994969 | 23 | 0.991650 | 0 | 0 | stdout == Play! |
| bigtex | PASS | +0 | 125 | 120 | 0 | 0.998606 | 0.999957 | 32 | 0.998593 | 0 | 0 | stdout == Play! |
| clut | PASS | +1 | 125 | 120 | 0 | 0.999879 | 0.999915 | 85 | 0.999879 | 0 | 0 | stdout == Play! |
| clutcsm | PASS | +1 | 125 | 120 | 0 | 0.999990 | 0.999990 | 3 | 0.999994 | 0 | 0 | stdout == Play! |
| coverflow | PASS | +0 | 120 | 120 | 0 | 1.000000 | 1.000000 | 10 | - | 0 | 0 | reference golden, not Play! |
| cube | PASS | +1 | 125 | 120 | 0 | 0.999986 | 0.999998 | 15 | 0.999925 | 0 | 0 | stdout == Play! |
| fb | PASS | +2 | 125 | 120 | 0 | 0.999925 | 0.999943 | 81 | 0.999883 | 0 | 0 | stdout == Play! |
| fhdbg | PASS | +0 | 120 | 118 | 0 | 0.996849 | 0.996950 | 182 | 0.989705 | 0 | 0 | picture switch: frames 242,243 not gated (DECISIONS #49); reference analytic:fhdbg, not Play! |
| font | PASS | +1 | 125 | 120 | 0 | 0.999902 | 0.999905 | 4 | 0.999926 | 0 | 0 | stdout == Play! |
| fontm | PASS | +1 | 125 | 120 | 0 | 0.998634 | 0.998858 | 106 | 0.995555 | 0 | 0 | stdout == Play! |
| hires | PASS | +0 | 120 | 120 | 0 | 0.987955 | 0.997177 | 183 | 0.980865 | 0 | 0 | region 0,0,150,448 (DECISIONS #42); reference analytic:hires, not Play! |
| modetest | PASS | -2 | 125 | 120 | 0 | 0.999869 | 0.999872 | 6 | 0.999796 | 0 | 0 | stdout not compared (DECISIONS #50 (stdout: Play!'s padman reports 0 pad modes, #36)) |
| modetesthires | PASS | +0 | 120 | 120 | 0 | 0.999361 | 0.999361 | 7 | 0.999338 | 0 | 0 | reference analytic:modetesthires, not Play! |
| pixelperfect | PASS | +3 | 125 | 120 | 0 | 1.000000 | 1.000000 | 1 | 1.000000 | 0 | 0 | no picture on either side: offset from the first colour change (recomp 3 / Play! 6); stdout == Play!; every compared Play! frame is one flat colour |
| png-texture | PASS | +3 | 125 | 120 | 0 | 0.999955 | 0.999968 | 107 | 0.999898 | 0 | 0 | stdout == Play! |
| texstream | PASS | +3 | 125 | 120 | 0 | 0.999979 | 0.999980 | 6 | 0.999960 | 0 | 0 | stdout == Play! |
| textures | PASS | +2 | 125 | 120 | 0 | 0.999983 | 0.999983 | 4 | 0.999956 | 0 | 0 | stdout == Play! |
| vsync | PASS | +1 | 112 | 108 | 0 | 0.999991 | 0.999993 | 54 | 0.999983 | 0 | 0 | settle: frames 1,2,52,53 not gated (DECISIONS #44); stdout == Play! (digits masked); program exited at frame 112 (exit 0), compared 1..112; region mask:vsync (DECISIONS #40, #44, #48, #50) |
| pixelperfect-rgba | FAIL | +3 | 125 | 120 | 59 | 0.944956 | 0.972436 | 3 | 0.944622 | 0 | 0 | stdout == Play! |
| hires-teapot | PASS | +0 | 120 | 120 | 0 | 1.000000 | 1.000000 | 64 | - | 0 | 0 | region 150,0,490,448 (DECISIONS #47 (regression lock only)); reference golden, not Play! |

gskit-gate: interp 21/21 pass
diagnostic rows (gate=no, not counted): pixelperfect-rgba FAIL

## gsKit SSIM gate, mode translated

- recomp build: commit `666696a16903cb01511f942be624d81a893c57e2`, dirty: no, recomp sha256 `63d175dbfaf2f463e7d0e43ab4fc5adcaf2db4e79164eaad4583179a0073f021`

luma SSIM (gated), recomp frame N vs Play! frame N+offset over 120 frames from the first frame both have (offset = onset difference in [-3, +5], else +1, locked in tests/golden/gskit/offsets.tsv); pass = min >= 0.97. min_rgb = the mean of R, G and B SSIM, reported, not gated (every passing row with an RGB value is >= 0.97 there too).

| name | result | offset | frames_drawn | compared | below | min | mean | worst_frame | min_rgb | build | run | note |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| alpha | PASS | +1 | 125 | 120 | 0 | 0.997874 | 0.998074 | 28 | 0.997947 | 0 | 0 | stdout == Play! |
| atlas | PASS | +3 | 125 | 120 | 0 | 0.999976 | 0.999978 | 60 | 0.999883 | 0 | 0 | stdout == Play! |
| basic | PASS | +1 | 125 | 120 | 0 | 0.991769 | 0.994969 | 23 | 0.991650 | 0 | 0 | stdout == Play! |
| bigtex | PASS | +0 | 125 | 120 | 0 | 0.998606 | 0.999957 | 32 | 0.998593 | 0 | 0 | stdout == Play! |
| clut | PASS | +1 | 125 | 120 | 0 | 0.999879 | 0.999915 | 85 | 0.999879 | 0 | 0 | stdout == Play! |
| clutcsm | PASS | +1 | 125 | 120 | 0 | 0.999990 | 0.999990 | 3 | 0.999994 | 0 | 0 | stdout == Play! |
| coverflow | PASS | +0 | 120 | 120 | 0 | 1.000000 | 1.000000 | 10 | - | 0 | 0 | reference golden, not Play! |
| cube | PASS | +1 | 125 | 120 | 0 | 0.999986 | 0.999998 | 15 | 0.999925 | 0 | 0 | stdout == Play! |
| fb | PASS | +2 | 125 | 120 | 0 | 0.999925 | 0.999943 | 81 | 0.999883 | 0 | 0 | stdout == Play! |
| fhdbg | PASS | +0 | 120 | 118 | 0 | 0.996849 | 0.996950 | 182 | 0.989705 | 0 | 0 | picture switch: frames 242,243 not gated (DECISIONS #49); reference analytic:fhdbg, not Play! |
| font | PASS | +1 | 125 | 120 | 0 | 0.999902 | 0.999905 | 4 | 0.999926 | 0 | 0 | stdout == Play! |
| fontm | PASS | +1 | 125 | 120 | 0 | 0.998634 | 0.998858 | 106 | 0.995555 | 0 | 0 | stdout == Play! |
| hires | PASS | +0 | 120 | 120 | 0 | 0.987955 | 0.997177 | 183 | 0.980865 | 0 | 0 | region 0,0,150,448 (DECISIONS #42); reference analytic:hires, not Play! |
| modetest | PASS | -2 | 125 | 120 | 0 | 0.999869 | 0.999872 | 6 | 0.999796 | 0 | 0 | stdout not compared (DECISIONS #50 (stdout: Play!'s padman reports 0 pad modes, #36)) |
| modetesthires | PASS | +0 | 120 | 120 | 0 | 0.999361 | 0.999361 | 7 | 0.999338 | 0 | 0 | reference analytic:modetesthires, not Play! |
| pixelperfect | PASS | +3 | 125 | 120 | 0 | 1.000000 | 1.000000 | 1 | 1.000000 | 0 | 0 | no picture on either side: offset from the first colour change (recomp 3 / Play! 6); stdout == Play!; every compared Play! frame is one flat colour |
| png-texture | PASS | +3 | 125 | 120 | 0 | 0.999955 | 0.999968 | 107 | 0.999898 | 0 | 0 | stdout == Play! |
| texstream | PASS | +3 | 125 | 120 | 0 | 0.999979 | 0.999980 | 6 | 0.999960 | 0 | 0 | stdout == Play! |
| textures | PASS | +2 | 125 | 120 | 0 | 0.999983 | 0.999983 | 4 | 0.999956 | 0 | 0 | stdout == Play! |
| vsync | PASS | +1 | 112 | 108 | 0 | 0.999991 | 0.999993 | 54 | 0.999983 | 0 | 0 | settle: frames 1,2,52,53 not gated (DECISIONS #44); stdout == Play! (digits masked); program exited at frame 112 (exit 0), compared 1..112; region mask:vsync (DECISIONS #40, #44, #48, #50) |
| pixelperfect-rgba | FAIL | +3 | 125 | 120 | 59 | 0.944956 | 0.972436 | 3 | 0.944622 | 0 | 0 | stdout == Play! |
| hires-teapot | PASS | +0 | 120 | 120 | 0 | 1.000000 | 1.000000 | 64 | - | 0 | 0 | region 150,0,490,448 (DECISIONS #47 (regression lock only)); reference golden, not Play! |

gskit-gate: translated 21/21 pass
diagnostic rows (gate=no, not counted): pixelperfect-rgba FAIL
