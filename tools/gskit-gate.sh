#!/bin/sh
# M3 SSIM gate over the gsKit examples (docs/gskit-status.md). Run from the repo root on the host:
#
#   tools/gskit-gate.sh [--translated] [--jobs N] [--timeout S] [--stride K] [NAME...]
#
# NAME defaults to every row (the 20 examples and the extra rows of tools/gskit-gate.tsv). Four
# steps, each in its container (tools/gskit-gate.py): recomp build + run (build), Play! frames
# 1..126 cached by ELF/host dir/patch set/run.sh/ssim.py/oracle image (oracle), SSIM +
# runs/gskit-gate/<mode>/summary.{tsv,md} (build), and with no NAME the all-row summary. RECOMP
# (path inside the container, default /work/build/linux-release/recomp) and GATE_BUILD pick the
# recomp binary and build dir.
set -eu
cd "$(dirname "$0")/.."
MODE=interp
OPTS=""
NAMES=""
while [ $# -gt 0 ]; do
    case "$1" in
        --translated) MODE=translated; shift ;;
        --jobs|--timeout|--stride) OPTS="$OPTS $1 $2"; shift 2 ;;
        -*) echo "usage: $0 [--translated] [--jobs N] [--timeout S] [--stride K] [NAME...]" >&2; exit 2 ;;
        *) NAMES="$NAMES $1"; shift ;;
    esac
done
export MSYS_NO_PATHCONV=1
ENVS="-e RECOMP=${RECOMP:-/work/build/linux-release/recomp} -e RECOMP_JOBS=${RECOMP_JOBS:-} -e GATE_BUILD=${GATE_BUILD:-/work/build/gskit-gate/$MODE}"
ORACLE_IMAGE=$(docker image inspect -f '{{.Id}}' recomp-oracle)
# shellcheck disable=SC2086
docker compose run --rm $ENVS build python3 tools/gskit-gate.py recomp $MODE $OPTS $NAMES
# shellcheck disable=SC2086
docker compose run --rm -e ORACLE_IMAGE="$ORACLE_IMAGE" oracle python3 tools/gskit-gate.py oracle $OPTS $NAMES
# shellcheck disable=SC2086
docker compose run --rm build python3 tools/gskit-gate.py compare $MODE $OPTS $NAMES
[ -n "$NAMES" ] || docker compose run --rm build python3 tools/gskit-gate.py summary $MODE
