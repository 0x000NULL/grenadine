#!/bin/sh
# Legal guardrail, run by `make check` and the pre-commit hook. Fails the build if anything that
# looks like a BIOS, a retail image, or a reference to the sibling emulator's ROM folder is tracked.
# Any exclusion added here needs a DECISIONS.md entry.
set -eu
fail() { echo "LEGAL: $1"; exit 1; }

# 0. git must see the checkout: every check below reads `git ls-files`, and a git that refuses the
#    repo (e.g. "dubious ownership" on a bind mount) prints nothing, which would pass vacuously.
n=$(git ls-files | wc -l) && [ "$n" -gt 0 ] || fail "git ls-files lists no files (is git refusing the repo?)"

# 1. no disc/BIOS image files tracked anywhere (self-made ISOs live in dist/, never committed)
f=$(git ls-files | grep -Ei '\.(iso|chd|cue|img|mdf|nrg|rom)$' || true)
[ -z "$f" ] || fail "image files tracked: $f"

# 2. BIOS signatures in tracked files (heuristic). Tracking .md files and the HLE module table
#    legitimately mention rom0: names, and so do the own-built ps2autotests ELFs under
#    tests/elf/bin/autotests-own/: they statically link ps2sdk's libcglue, whose rom-info probe
#    (SetupRomInfo/IsT10K, timezone glue) carries the path string "rom:ROMVER" (DECISIONS.md #11).
#    Those ELFs are built from source in recomp-ps2dev and listed in its SHA256SUMS manifest; the
#    exclusion also covers the upstream prebuilts under tests/elf/bin/autotests/ (none of which
#    contains a signature today). The ps2sdk samples and own ps2sdk programs under
#    tests/elf/bin/samples/ link the same libcglue and carry the same string (DECISIONS.md #19),
#    and so do the gsKit examples under tests/elf/bin/gskit/ (DECISIONS.md #27) and the Doom ELFs
#    under tests/elf/bin/doom/ (DECISIONS.md #60).
sig=$(git ls-files -z | xargs -0 grep -laE 'SCPH-?[0-9]{5}|ROMVER|rom0:OSDSYS|PlayStation 2 BIOS' 2>/dev/null \
   | grep -vE '^(PLAN|CONTRIBUTING|DECISIONS|LICENSES|TARGETS|README|QUESTIONS|BLOCKERS)\.md$|^docs/[^/]*\.md$|^platforms/ps2/src/hle/|^platforms/ps2/src/iop/|^tests/unit/sif_test\.cpp$|^tests/unit/fileio_test\.cpp$|^tools/legal-scan\.sh$|^tests/elf/bin/autotests(-own)?/.*\.elf$|^tests/elf/bin/samples/.*\.elf$|^tests/elf/bin/gskit/.*\.elf$|^tests/elf/bin/doom/.*\.elf$' || true)
[ -z "$sig" ] || fail "BIOS signature in: $sig"

# 3. size cap on tracked files (8 MB); a submodule shows up in ls-files as a directory (gitlink)
big=$(git ls-files -z | xargs -0 -I{} sh -c 'test -d "{}" || test $(wc -c < "{}") -le 8388608 || echo "{}"' || true)
[ -z "$big" ] || fail "tracked file > 8 MB: $big"

# 4. never reference the sibling emulator's ROM folder
ref=$(git grep -nE '(ps2emu|pomegranate)[/\\]+roms' -- . ':!tools/legal-scan.sh' ':!CONTRIBUTING.md' ':!DECISIONS.md' ':!PLAN.md' ':!QUESTIONS.md' || true)
[ -z "$ref" ] || fail "reference to ../ps2emu/roms: $ref"

# 5. every tracked ELF has a ledger line. The ps2autotests conformance ELFs (upstream's prebuilt
#    binaries, all 24 tests) are listed by name in tests/elf/bin/autotests/SHA256SUMS.upstream, and
#    the own builds kept for build reproducibility in tests/elf/bin/autotests-own/SHA256SUMS
#    (committed manifests whose own sha256s are the TARGETS.md #1 row), so those manifests count
#    as their ledger line (DECISIONS.md #11). Likewise the ps2sdk samples and own ps2sdk programs
#    under tests/elf/bin/samples/ are listed in tests/elf/bin/samples/SHA256SUMS, the TARGETS.md #2
#    row (DECISIONS.md #19), and the gsKit examples under tests/elf/bin/gskit/ in
#    tests/elf/bin/gskit/SHA256SUMS, the TARGETS.md #3 gsKit row (DECISIONS.md #27), and the Doom
#    ELFs under tests/elf/bin/doom/ in tests/elf/bin/doom/SHA256SUMS, the TARGETS.md #5 row (#60).
for e in $(git ls-files '*.elf'); do
  b=$(basename "$e")
  if grep -q "$b" TARGETS.md LICENSES.md; then continue; fi
  case "$e" in
    tests/elf/bin/autotests/*)
      grep -qs " ${e#tests/elf/bin/autotests/}\$" tests/elf/bin/autotests/SHA256SUMS.upstream && continue ;;
    tests/elf/bin/autotests-own/*)
      grep -qs " ${e#tests/elf/bin/autotests-own/}\$" tests/elf/bin/autotests-own/SHA256SUMS && continue ;;
    tests/elf/bin/samples/*)
      grep -qs " ${e#tests/elf/bin/samples/}\$" tests/elf/bin/samples/SHA256SUMS && continue ;;
    tests/elf/bin/gskit/*)
      grep -qs " ${e#tests/elf/bin/gskit/}\$" tests/elf/bin/gskit/SHA256SUMS && continue ;;
    tests/elf/bin/doom/*)
      grep -qs " ${e#tests/elf/bin/doom/}\$" tests/elf/bin/doom/SHA256SUMS && continue ;;
  esac
  fail "$e not in TARGETS.md/LICENSES.md (or its ps2autotests / samples / gskit / doom manifest)"
done

echo LEGAL_OK
