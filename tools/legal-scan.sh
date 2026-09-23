#!/bin/sh
# Legal guardrail, run by `make check` and the pre-commit hook. Fails the build if anything that
# looks like a BIOS, a retail image, or a reference to the sibling emulator's ROM folder is tracked.
# Any exclusion added here needs a DECISIONS.md entry.
set -eu
fail() { echo "LEGAL: $1"; exit 1; }

# 1. no disc/BIOS image files tracked anywhere (self-made ISOs live in dist/, never committed)
f=$(git ls-files | grep -Ei '\.(iso|chd|cue|img|mdf|nrg|rom)$' || true)
[ -z "$f" ] || fail "image files tracked: $f"

# 2. BIOS signatures in tracked files (heuristic). Tracking .md files and the HLE module table
#    legitimately mention rom0: names, and so do the ps2autotests ELFs under
#    tests/elf/bin/autotests/: they statically link ps2sdk's libcglue, whose rom-info probe
#    (SetupRomInfo/IsT10K, timezone glue) carries the path string "rom:ROMVER" (DECISIONS.md #11).
#    Those ELFs are built from source in recomp-ps2dev and listed in the SHA256SUMS manifest.
sig=$(git ls-files -z | xargs -0 grep -laE 'SCPH-?[0-9]{5}|ROMVER|rom0:OSDSYS|PlayStation 2 BIOS' 2>/dev/null \
   | grep -vE '^(PLAN|CONTRIBUTING|DECISIONS|LICENSES|TARGETS|README|QUESTIONS|BLOCKERS)\.md$|^platforms/ps2/src/hle/|^platforms/ps2/src/iop/|^tests/unit/sif_test\.cpp$|^tools/legal-scan\.sh$|^tests/elf/bin/autotests/.*\.elf$' || true)
[ -z "$sig" ] || fail "BIOS signature in: $sig"

# 3. size cap on tracked files (8 MB); a submodule shows up in ls-files as a directory (gitlink)
big=$(git ls-files -z | xargs -0 -I{} sh -c 'test -d "{}" || test $(wc -c < "{}") -le 8388608 || echo "{}"' || true)
[ -z "$big" ] || fail "tracked file > 8 MB: $big"

# 4. never reference the sibling emulator's ROM folder
ref=$(git grep -nE 'ps2emu[/\\]+roms' -- . ':!tools/legal-scan.sh' ':!CONTRIBUTING.md' ':!DECISIONS.md' ':!PLAN.md' ':!QUESTIONS.md' || true)
[ -z "$ref" ] || fail "reference to ../ps2emu/roms: $ref"

# 5. every tracked ELF has a ledger line. ELFs built from the ps2autotests submodule are listed
#    by name in tests/elf/bin/autotests/SHA256SUMS, and upstream's prebuilt ELFs for the tests
#    that no longer build in SHA256SUMS.upstream (committed manifests whose own sha256s are the
#    TARGETS.md #1 row), so those manifests count as their ledger line (DECISIONS.md #11).
manifest=tests/elf/bin/autotests/SHA256SUMS
for e in $(git ls-files '*.elf'); do
  b=$(basename "$e")
  if grep -q "$b" TARGETS.md LICENSES.md; then continue; fi
  case "$e" in
    tests/elf/bin/autotests/*)
      grep -qs " ${e#tests/elf/bin/autotests/}\$" "$manifest" "$manifest.upstream" && continue ;;
  esac
  fail "$e not in TARGETS.md/LICENSES.md (or $manifest{,.upstream})"
done

echo LEGAL_OK
