# Contributing to Grenadine (recomp)

The tool, the binary and the CLI are called `recomp`. The brand is Grenadine, Fruit Basket No. 3
(brand kit: docs/branding/). M0-M4 have passed (M4 gate 2026-10-21, version 0.0.5-m4). Next comes
live play (a window, real-time pacing, focus-aware input), then M5.

The goal is that `recomp build <rom|elf> --platform ps2 --target x86_64-windows` produces a
standalone, zip-and-run native binary of that program. It needs no per-game configuration and no
hand-written stubs or function maps. Code the pipeline can't translate statically runs in the
embedded fallback interpreter. A profile-guided loop re-translates until no new code appears.

It's done when all of these hold:

- Every target in TARGETS.md builds from a clean checkout with one command.
- Each one runs its acceptance script on real Windows 11.
- Each one reports >=99% of executed cycles in translated code.
- The CPU conformance suite passes >=99%.

Targets are open-source / freely licensed PS2 homebrew only. DECISIONS.md records every design
decision, numbered. Source comments cite them as `DECISIONS #N`.

## Ground rules

Source comments cite these by number ("CONTRIBUTING.md rule 5").

1. Re-run the acceptance command yourself. Every change comes with the exact command that proves it
   (a ctest test, a gate script). Its literal output goes in the commit message. A claim that
   something passes is only accepted with that output.
2. The legal hard lines: no BIOS, no retail images or ELFs and no leaked Sony documents, not even
   for testing. Allowed references:
   - PS2Tek
   - ps2sdk headers and source
   - open-source emulators and recompilers under their licences, read for behaviour only
     (DECISIONS #31). Nothing is copied from them.

   Every target, dependency and borrowed file gets a TARGETS.md / LICENSES.md row before it lands
   (URL, commit, licence, sha256). A test that would need forbidden material is out of scope. Never
   read, reference, hash or test against the pomegranate (ps2emu) repository's `roms/` folder. The
   same goes for any other collection of retail images. `tools/legal-scan.sh` enforces this.
3. Never fake a pass. No deleted or skipped tests, no lowered thresholds or floors without a
   DECISIONS.md entry. No force pushes.
4. Keep questions out of the code. Some questions need a decision from outside (a Windows machine,
   hardware, a licence). Record one as an open question in its DECISIONS.md entry or the pull
   request, and keep working meanwhile.
5. The pipeline stays end-to-end green on every commit. That means hello.elf -> binary on Linux and
   cross-built for Windows. It holds even if coverage is 0% and everything runs in the interpreter.
6. Platform-specific code lives only in platforms/ps2/. Core stages are platform-agnostic by
   interface. But they implement only what the PS2 needs, with no speculative abstraction. A second
   front-end (R3000A) will be the test of the interface, not a design input before it exists.

Also:

- Builds run in Docker, never with host compilers. `make <target>` on the host forwards into the
  `recomp-build` container (compose.yaml: Ubuntu 24.04, gcc-13, clang-18, mingw-w64). Build trees
  live in a named volume. `out/` and `dist/` are on the bind mount.
- Build parallelism is capped. `JOBS` (default 3) caps ninja. Never run two builds at once in a
  small Docker VM. Two unbounded builds have already exhausted one (DECISIONS #9).
- Test ELFs are built in `recomp-ps2dev` (`make elf`). They're committed under tests/elf/bin/ with
  their SHA256SUMS manifests, so `make check` never needs the cross toolchain. The exception is the
  GPL-2 Doom ELFs. `make doom-elf` builds them, and they are never committed (DECISIONS #70).
- `make check` must print `RECOMP_CHECK_OK`. Judge it by that result line, never by a grep exit
  code. `tools/legal-scan.sh` (inside `make check`) must print `LEGAL_OK` before any commit.
- Goldens (frame hashes under tests/golden/) are written only by `compare --update-golden`, after
  the frames have been reviewed.
- Windows acceptance runs on real Windows 11, never under Wine. The results are recorded in
  docs/m4-windows.tsv (DECISIONS #63).
- Read docs/branding/README.txt before you touch an icon, README or anything a user sees. The names
  and marks are not MIT-licensed (see `NOTICE`).
- Commits are signed, carry the test output in the body, and land fast-forward only.

## Layout

```
src/           the eight pipeline stages, platform-agnostic: ingest (ELF and disc readers),
               discover (inventory), lift (R5900 -> IR), emit (C++ per function), link (ninja
               build for the target), profile (the fixed-point loop), verify (autotests, samples,
               determinism), package; cli/ is the `recomp` command, common/ shared code
platforms/ps2/ everything PS2: the interpreter, EE kernel HLE, the HLE IOP (SIF, fileio, pad,
               audsrv, memory card), GS, DMAC, timers, the state hash
runtime/       the runtime linked into every produced binary
cmake/         the mingw-w64 toolchain file; CMakePresets.json has linux-release, linux-check
               (ASan/UBSan) and win-release
tests/unit/    doctest unit tests
tests/e2e/     end-to-end ctest scripts (hello, autotests and samples floors, gsKit frames, pad,
               audio, memory card, clock modes, fuzz)
tests/elf/     the test programs: own sources (ee/, audio/, mc/, doom/), the makefiles that build
               them in recomp-ps2dev, and bin/ with the committed ELFs and manifests
tests/golden/  pinned frame hashes; tests/gate/ the gate scripts' self-test
tools/         legal-scan.sh, the gates (gskit-gate, doom-gate, m4-gate), the Play! oracle
               (tools/oracle/), the differential fuzzer (tools/fuzz/), verify-head.sh
docker/        build.Dockerfile, ps2dev.Dockerfile, oracle.Dockerfile and the Play! patches
third_party/   doctest, libchdr, ps2autotests (submodule)
docs/          baselines, status and results per milestone, the oracle, pad scripts, the fuzzer
```

## Commands

```sh
git submodule update --init
make check                       # all presets, unit + e2e tests under ASan/UBSan, legal scan
make check JOBS=8 BUILD_DIR=build/t1
make build                       # release build of the host tool only
make elf                         # rebuild the committed test ELFs (recomp-ps2dev)
make doom-elf                    # build the Doom test ELFs (not committed)
make legal                       # tools/legal-scan.sh
make oracle-image && make oracle-smoke   # the Play! oracle (not part of make check)
tools/verify-head.sh             # make check on the committed HEAD in a clean worktree
tools/doom-fetch.sh              # once: Freedoom and the pinned doomgeneric archive into cache/doom/
BUILD_DIR=build/t1 tools/doom-gate.sh    # the Doom gate (docs/doom-gate.md)
BUILD_DIR=build/t1 tools/m4-gate.sh      # the M4 gate on a clean checkout
```

On a host whose GNU make is `gmake`, use `gmake`. Run `git` from the host shell, not inside the
container.

## CI

`.github/workflows/ci.yml` runs on GitHub-hosted runners and is started by hand
(workflow_dispatch). The `check` job builds the `recomp-build` image. It runs `make check` through
docker compose, as on a developer machine. The `doom-elf` job builds the Doom test ELFs from the
pinned doomgeneric commit. It checks them against tests/elf/bin/doom/SHA256SUMS. The native Windows
acceptance runs outside CI, which only cross-builds the .exe.
