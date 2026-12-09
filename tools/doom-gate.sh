#!/bin/sh
# M4.5 Doom gate (docs/doom-gate.md, DECISIONS #62). Run from the host, outside `make check` (it
# needs the Doom ELFs from `make doom-elf`, the Freedoom cache from tools/doom-fetch.sh, the
# recomp-oracle image and ~20 min):
#
#   BUILD_DIR=build/t6 tools/doom-gate.sh [--no-native] [--no-oracle] [--no-windows] [--no-strict-state]
#                                         [--skip-build]
#
# Steps (tools/doom-gate.py has the details and the policy):
#   1. native reference: tools/doom-native.sh build + run (2 ASLR-off runs == doomdemo.expected)
#   2. recomp builds of doomdemo.elf / doom.elf, interp + translated, x86_64-linux (and
#      x86_64-windows translated unless --no-windows), with $BUILD_DIR/linux-release/recomp
#   3. Linux runs, then Play! on doomdemo.elf (cached)
#   4. compare -> runs/doom-gate/summary.md, DOOM_GATE_OK / DOOM_GATE_FAIL;
#      unless --no-windows: the Windows package out/doom-win/ + out/doom-win.zip (check.ps1 inside)
# doom.elf's interp and translated final state hashes must be equal (DECISIONS #61); --no-strict-state
# turns that check off (diagnosis only, the gate verdict then is not the M4 gate).
# Builds take a build slot and runs a title slot (~/work/HEAVY-LOCK.md) when ~/work/heavy-lock.sh
# exists; DOOM_GATE_NOLOCK=1 skips that. RECOMP_JOBS (default 8) caps the emitted-code builds.
set -eu
cd "$(dirname "$0")/.."
NATIVE=1; ORACLE=1; WINDOWS=1; SKIPBUILD=0; CMP=""
while [ $# -gt 0 ]; do
    case "$1" in
        --no-native) NATIVE=0 ;;
        --no-oracle) ORACLE=0; CMP="$CMP --no-oracle" ;;
        --no-windows) WINDOWS=0 ;;
        --no-strict-state) CMP="$CMP --no-strict-state" ;;
        --skip-build) SKIPBUILD=1; CMP="$CMP --skip-build" ;;
        *) echo "usage: $0 [--no-native] [--no-oracle] [--no-windows] [--no-strict-state] [--skip-build]" >&2; exit 2 ;;
    esac
    shift
done
BUILD_DIR=${BUILD_DIR:-build}
# The Doom ELFs are not committed (GPL-2, DECISIONS #70): without them the gate is skipped, not
# failed. With them they must be the bytes of the committed tests/elf/bin/doom/SHA256SUMS (doom.mk
# rewrites that manifest from what it built, so it must also be unchanged).
if [ ! -f tests/elf/bin/doom/doom.elf ] || [ ! -f tests/elf/bin/doom/doomdemo.elf ]; then
    echo "doom-gate: SKIP: tests/elf/bin/doom/{doom,doomdemo}.elf are not built (never committed); run \`make doom-elf\`"
    echo DOOM_GATE_SKIP
    exit 0
fi
{ git diff --quiet -- tests/elf/bin/doom/SHA256SUMS && (cd tests/elf/bin/doom && sha256sum -c --quiet SHA256SUMS); } || \
    { echo "doom-gate: the Doom ELFs are not the committed tests/elf/bin/doom/SHA256SUMS bytes"; echo DOOM_GATE_FAIL; exit 1; }
# Prerequisites up front (review N7, DECISIONS #68), before any slot or build.
DGC=$(sed -n 's/^DG_COMMIT=//p' tools/doom-archive-check.sh)
miss=""
{ [ -f cache/doom/host/freedoom2.wad ] && [ -f "cache/doom/dl/doomgeneric-$DGC.tar.gz" ]; } || \
    miss="$miss
  tools/doom-fetch.sh      # once: Freedoom 0.13.0 and the pinned doomgeneric archive into cache/doom/"
[ $ORACLE = 0 ] || docker image inspect recomp-oracle >/dev/null 2>&1 || \
    miss="$miss
  make oracle-image        # once per machine (build slot): the Play! oracle image recomp-oracle"
[ -z "$miss" ] || { echo "doom-gate: missing prerequisites; create them first:$miss"; echo DOOM_GATE_FAIL; exit 1; }
ENVS="-e BUILD_DIR=$BUILD_DIR -e RECOMP_JOBS=${RECOMP_JOBS:-8}"
[ -z "${RECOMP:-}" ] || ENVS="$ENVS -e RECOMP=$RECOMP"
[ -z "${GATE_BUILD:-}" ] || ENVS="$ENVS -e GATE_BUILD=$GATE_BUILD"
PY="python3 tools/doom-gate.py"
mkdir -p runs/doom-gate
rm -f runs/doom-gate/native.log

LOCK=""
if [ -z "${DOOM_GATE_NOLOCK:-}" ] && [ -f "$HOME/work/heavy-lock.sh" ]; then
    export HEAVY_LOCK_OWNER=${HEAVY_LOCK_OWNER:-grenadine}
    # shellcheck disable=SC1091
    . "$HOME/work/heavy-lock.sh"
    USE_LOCK=1
else
    USE_LOCK=0
fi
take() { [ $USE_LOCK = 0 ] || LOCK=$(wait_slot "$1" "recomp: doom-gate $2"); }
release() { [ -z "$LOCK" ] || release_slot "$LOCK" || true; LOCK=""; }
trap 'release' EXIT INT TERM

# 1. native reference
if [ $NATIVE = 1 ]; then
    take build "native build"; tools/doom-native.sh build; release
    take title "native runs"
    st=0; NOBUILD=1 tools/doom-native.sh run > runs/doom-gate/native.log 2>&1 || st=$?
    release
    cat runs/doom-gate/native.log
    [ $st = 0 ] && grep -qx DOOM_NATIVE_OK runs/doom-gate/native.log || { echo "doom-gate: native reference failed"; echo DOOM_GATE_FAIL; exit 1; }
fi
# 2. recomp builds
if [ $SKIPBUILD = 0 ]; then
    W=""; [ $WINDOWS = 0 ] || W=--windows
    take build "recomp builds"
    # shellcheck disable=SC2086
    st=0; docker compose run --rm $ENVS build $PY build $W || st=$?
    release
    [ $st = 0 ] || { echo "doom-gate: build step failed"; echo DOOM_GATE_FAIL; exit 1; }
fi
# 3. runs (one title slot, one run at a time)
take title "runs"
# shellcheck disable=SC2086
docker compose run --rm $ENVS build $PY run
if [ $ORACLE = 1 ]; then
    ORACLE_IMAGE=$(docker image inspect -f '{{.Id}}' recomp-oracle)
    docker compose run --rm -e ORACLE_IMAGE="$ORACLE_IMAGE" oracle $PY oracle || true
fi
release
# 4. compare (+ Windows package)
# shellcheck disable=SC2086
st=0; docker compose run --rm $ENVS build $PY compare $CMP || st=$?
if [ $WINDOWS = 1 ]; then
    # shellcheck disable=SC2086
    docker compose run --rm $ENVS build $PY winpkg || st=1
fi
[ $NATIVE = 1 ] || echo "doom-gate: NOTE native reference not re-run (--no-native)"
# the verdict is the last line
if [ $st = 0 ]; then tail -n 1 runs/doom-gate/summary.md; else echo DOOM_GATE_FAIL; fi
exit $st
