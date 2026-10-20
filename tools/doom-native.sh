#!/bin/sh
# Native Linux reference of the Doom target (TARGETS.md #5, DECISIONS #60): the pristine
# doomgeneric core of the pinned archive + tests/elf/doom/doomgeneric_headless.c (demo variant,
# virtual clock, per-frame CRC lines), built in the recomp-build container.
#
#   tools/doom-native.sh build        -> out/doom-native/doomdemo
#   tools/doom-native.sh run [N]      -> build, then N runs (default 2) on cache/doom/host/freedoom2.wad
#                                        with ASLR off; run i writes out/doom-native/run<i>/{stdout,
#                                        stderr,dg.txt} (dg.txt = the DG lines); all must be identical
#                                        and equal tests/elf/doom/doomdemo.expected; then ASLR_RUNS
#                                        (default 4) runs with ASLR on list the frames whose CRC depends
#                                        on heap addresses (out/doom-native/addrdep, compared with
#                                        tests/elf/doom/doomdemo.addrdep); prints DOOM_NATIVE_OK
#   tools/doom-native.sh freeze       -> as run, then (re)writes doomdemo.expected and doomdemo.addrdep
#   tools/doom-native.sh dump F1,F2.. -> one ASLR-off run that also writes the 320x200 32-bit screen
#                                        buffer of those DGFRAMEs to out/doom-native/dump/dg_NNNN.raw
#                                        (doomgeneric_headless.c DG_DUMP_*); its DG lines must still
#                                        equal doomdemo.expected; prints DOOM_NATIVE_DUMP_OK
#
# Needs tools/doom-fetch.sh first (archive + WAD in cache/doom/). On the host the script re-runs
# itself in the build container; JOBS (default 3) caps the parallel compiles. NOBUILD=1 reuses
# out/doom-native/doomdemo (build under a build slot, then run under a title slot).
set -eu
cd "$(dirname "$0")/.."
if [ -z "${RECOMP_IN_CONTAINER:-}" ]; then
    # The recomp-build image, as `make` uses it, but through `docker run`: the runs need
    # `setarch -R` (personality(ADDR_NO_RANDOMIZE)), which Docker's default seccomp profile
    # refuses, and `docker compose run` cannot relax it per run. Nothing else is privileged.
    exec docker run --rm --security-opt seccomp=unconfined -v "$(pwd):/work" -w /work \
        -e RECOMP_IN_CONTAINER=1 -e JOBS="${JOBS:-3}" -e NOBUILD="${NOBUILD:-}" \
        -e ASLR_RUNS="${ASLR_RUNS:-4}" recomp-build sh tools/doom-native.sh "$@"
fi

DG_COMMIT=e257a09527062bfb986b6e5e0780839b6cbd5b71
DG_SHA256=26f8f60daa6c6e4d3c01e5eac9fb700d592dede803d13ac848154ff356b2a2e7
TAR=cache/doom/dl/doomgeneric-$DG_COMMIT.tar.gz
WAD=cache/doom/host/freedoom2.wad
OUT=out/doom-native
EXPECTED=tests/elf/doom/doomdemo.expected
# Fixed scratch path: the engine's Z_ChangeTag macro records __FILE__, compiled here as the bare
# file name from inside the source directory (as doomgeneric's Makefile does).
BUILD=/tmp/doom-native-build
SRC=$BUILD/doomgeneric-$DG_COMMIT/doomgeneric
# Same defines as tests/elf/doom.mk: doomgeneric's Makefile's (-DNORMALUNIX -DLINUX -DSNDSERV
# -D_DEFAULT_SOURCE), a 320x200 framebuffer (scale 1), the demo variant.
CC=${CC:-gcc}
CFLAGS="-O2 -Wall -DNORMALUNIX -DLINUX -DSNDSERV -D_DEFAULT_SOURCE -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 -DDG_DEMO -DDG_IWAD=\"freedoom2.wad\""
MODE=${1:-build}
RUNS=${2:-2}

[ "${NOBUILD:-}" = 1 ] || [ -f "$TAR" ] || { echo "doom-native: $TAR missing; run tools/doom-fetch.sh"; exit 1; }
[ "${NOBUILD:-}" = 1 ] || echo "$DG_SHA256  $TAR" | sha256sum -c --quiet -
if [ "${NOBUILD:-}" != 1 ]; then
    rm -rf "$BUILD"
    mkdir -p "$BUILD" "$OUT"
    tar -xzf "$TAR" -C "$BUILD"
    LAYER=$(pwd)/tests/elf/doom
    OBJS=$(grep -v '^#' tests/elf/doom/engine.list | tr -s ' \n' '\n' | grep . | sed 's/$/.o/' | tr '\n' ' ')
    ( cd "$SRC" && echo $OBJS | tr ' ' '\n' | grep . | \
        xargs -P "${JOBS:-3}" -I{} sh -c 'f={}; $0 '"$CFLAGS"' -c ${f%.o}.c -o $f' "$CC" )
    ( cd "$SRC" && $CC $CFLAGS -I. -c "$LAYER/doomgeneric_headless.c" -o doomgeneric_headless.o && \
        $CC -o "$BUILD/doomdemo" $OBJS doomgeneric_headless.o -lm )
    cp "$BUILD/doomdemo" "$OUT/doomdemo"
    echo "doom-native: built $OUT/doomdemo ($($CC --version | head -n 1))"
fi
[ "$MODE" = build ] && exit 0

[ -f "$WAD" ] || { echo "doom-native: $WAD missing; run tools/doom-fetch.sh"; exit 1; }
# rundemo <dir> <prefix>: one run in a fresh directory (the engine mkdirs ./.savegame/ there).
rundemo() {
    rm -rf "$1"; mkdir -p "$1"
    ln -s "$(pwd)/$WAD" "$1/freedoom2.wad"
    st=0
    ( cd "$1" && $2 "$(pwd)/../doomdemo" > stdout 2> stderr ) || st=$?
    grep '^DG' "$1/stdout" > "$1/dg.txt" || true
    echo "doom-native: $1 exit $st, $(grep -c '^DGFRAME' "$1/dg.txt") frames, $(tail -n 1 "$1/dg.txt")"
    [ $st = 0 ] || { echo "doom-native: $1 failed"; tail -n 5 "$1/stderr"; exit 1; }
}
if [ "$MODE" = dump ]; then
    [ -n "${2:-}" ] || { echo "doom-native: dump needs a frame list"; exit 2; }
    rm -rf "$OUT/dump"; mkdir -p "$OUT/dump"
    rundemo "$OUT/dumprun" "env DG_DUMP_DIR=$(pwd)/$OUT/dump DG_DUMP_FRAMES=$2 setarch -R"
    cmp "$OUT/dumprun/dg.txt" "$EXPECTED" || { echo "doom-native: dumping run differs from $EXPECTED"; exit 1; }
    echo "doom-native: dumped $(ls "$OUT/dump" | wc -l) frames to $OUT/dump; DG lines == $EXPECTED"
    echo DOOM_NATIVE_DUMP_OK
    exit 0
fi
# The reference: RUNS runs with address-space randomisation off (setarch -R); they must be
# byte-identical. Then ASLR_RUNS runs with it on: frames whose CRC changes there read memory that
# holds heap addresses (DECISIONS #60) and are listed in doomdemo.addrdep.
ASLR_RUNS=${ASLR_RUNS:-4}
i=1
while [ $i -le "$RUNS" ]; do
    rundemo "$OUT/run$i" "setarch -R"
    [ $i = 1 ] || cmp "$OUT/run1/dg.txt" "$OUT/run$i/dg.txt" || { echo "doom-native: run $i differs from run 1"; exit 1; }
    i=$((i + 1))
done
: > "$OUT/addrdep"
i=1
while [ $i -le "$ASLR_RUNS" ]; do
    rundemo "$OUT/aslr$i" ""
    diff "$OUT/run1/dg.txt" "$OUT/aslr$i/dg.txt" | sed -n 's/^< DGFRAME \([0-9]*\) .*/\1/p' >> "$OUT/addrdep" || true
    i=$((i + 1))
done
sort -n -u "$OUT/addrdep" -o "$OUT/addrdep"
if [ "$MODE" = freeze ]; then
    cp "$OUT/run1/dg.txt" "$EXPECTED"
    cp "$OUT/addrdep" "${EXPECTED%.expected}.addrdep"
    echo "doom-native: wrote $EXPECTED and ${EXPECTED%.expected}.addrdep"
fi
cmp "$OUT/run1/dg.txt" "$EXPECTED" || { echo "doom-native: output differs from $EXPECTED"; exit 1; }
# A new address-dependent frame is a finding, not a failure (ASLR is random); report it.
extra=$(comm -23 "$OUT/addrdep" "${EXPECTED%.expected}.addrdep" | tr '\n' ' ')
[ -z "$extra" ] || echo "doom-native: NOTE frames address-dependent in these ASLR runs but not in ${EXPECTED%.expected}.addrdep: $extra"
echo "doom-native: $RUNS runs (ASLR off) identical, == $EXPECTED (sha256 $(sha256sum "$EXPECTED" | cut -d' ' -f1)); address-dependent frames under ASLR: $(tr '\n' ' ' < "$OUT/addrdep")"
echo DOOM_NATIVE_OK
