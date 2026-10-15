#!/bin/sh
# Container half of the gsKit cross-host check (M3.6c, docs/gskit-status.md "Cross-host"); the host
# half is tools/gskit-cross.ps1, which calls this in the build container:
#
#   tools/gskit-cross.sh <interp|translated> NAME...
#
# Per example: recomp build --target x86_64-windows into GATE_BUILD (the gate's --out dir, so a
# translated build starts from the gate's converged inventory), with the gate's flags; then the
# Linux binary of that same build runs --headless --frames FRAMES --deterministic --hash-out
# --dump-dir. Leaves out/gskit-cross/<mode>/<name>/{<name>.exe, build.json, linux.hash.json,
# linux.frames.sha256, build.log, linux.rc}.
set -eu
cd "$(dirname "$0")/.."
ROOT=$(pwd)
MODE=$1
shift
RECOMP=${RECOMP:-/work/build/linux-release/recomp}
BUILD=${GATE_BUILD:-/work/build/gskit-gate/$MODE}
JOBS=${RECOMP_JOBS:-2}
FRAMES=${FRAMES:-120}
G=$ROOT/tests/elf/bin/gskit
case $MODE in
    interp) BFLAGS="--rounds 1 --no-translate --profile-frames 1"; RFLAGS=--no-translate ;;
    translated) BFLAGS="--profile-frames 120"; RFLAGS= ;;  # 120 = the gate's FRAMES (tools/gskit-gate.py)
    *) echo "usage: $0 <interp|translated> NAME..." >&2; exit 2 ;;
esac
host_copy() {
    d=$(mktemp -d)
    if [ -d "$G/host/$1" ]; then cp -r "$G/host/$1/." "$d/"; fi
    echo "$d"
}
for n in "$@"; do
    o=$ROOT/out/gskit-cross/$MODE/$n
    rm -rf "$o"
    mkdir -p "$o"
    hd=$(host_copy "$n")
    # shellcheck disable=SC2086
    if ! "$RECOMP" build "$G/$n.elf" --platform ps2 --target x86_64-windows --out "$BUILD" --no-package \
            --jobs "$JOBS" --host-dir "$hd" $BFLAGS > "$o/build.log" 2>&1; then
        echo "$n: build failed (see $o/build.log)"
        rm -rf "$hd"
        continue
    fi
    rm -rf "$hd"
    cp "$BUILD/$n/x86_64-windows/$n.exe" "$BUILD/$n/build.json" "$o/"
    hd=$(host_copy "$n")
    rc=0
    # shellcheck disable=SC2086
    (cd "$hd" && "$BUILD/$n/x86_64-linux/$n" --headless $RFLAGS --frames "$FRAMES" --deterministic \
        --host-dir "$hd" --hash-out "$o/linux.hash.json" --dump-dir "$o/frames" > "$o/linux.out" 2>&1) || rc=$?
    rm -rf "$hd"
    echo "$rc" > "$o/linux.rc"
    (cd "$o/frames" && sha256sum -- *.png) > "$o/linux.frames.sha256"
    rm -rf "$o/frames"
    echo "$n: linux rc=$rc frames=$(wc -l < "$o/linux.frames.sha256") hash.json=$(sha256sum < "$o/linux.hash.json" | cut -c1-16)"
done
