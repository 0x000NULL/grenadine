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
#    legitimately mention rom0: names.
sig=$(git ls-files -z | xargs -0 grep -laE 'SCPH-?[0-9]{5}|ROMVER|rom0:OSDSYS|PlayStation 2 BIOS' 2>/dev/null \
   | grep -vE '^(PLAN|CONTRIBUTING|DECISIONS|LICENSES|TARGETS|README|QUESTIONS|BLOCKERS)\.md$|^platforms/ps2/src/hle/|^tools/legal-scan\.sh$' || true)
[ -z "$sig" ] || fail "BIOS signature in: $sig"

# 3. size cap on tracked files (8 MB)
big=$(git ls-files -z | xargs -0 -I{} sh -c 'test $(wc -c < "{}") -le 8388608 || echo "{}"' || true)
[ -z "$big" ] || fail "tracked file > 8 MB: $big"

# 4. never reference the sibling emulator's ROM folder
ref=$(git grep -nE 'ps2emu[/\\]+roms' -- . ':!tools/legal-scan.sh' ':!CONTRIBUTING.md' ':!DECISIONS.md' ':!PLAN.md' ':!QUESTIONS.md' || true)
[ -z "$ref" ] || fail "reference to ../ps2emu/roms: $ref"

# 5. every tracked ELF has a ledger line
for e in $(git ls-files '*.elf'); do
  b=$(basename "$e")
  grep -q "$b" TARGETS.md LICENSES.md || fail "$e not in TARGETS.md/LICENSES.md"
done

echo LEGAL_OK
