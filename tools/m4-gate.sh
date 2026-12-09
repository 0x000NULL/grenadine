#!/bin/sh
# M4 gate (milestone M4, IOP HLE, M4.6, DECISIONS #63). Run from the host on a clean checkout:
#
#   BUILD_DIR=build/t7 JOBS=8 tools/m4-gate.sh [--allow-dirty] [--check-log FILE] [--reuse-doom]
#                                              [--windows-packages] [--no-doom]
#
# Checks every M4 acceptance item and writes runs/m4-gate/summary.{md,tsv} and docs/m4-results.md;
# the last line is M4_GATE_OK or M4_GATE_FAIL (M4_LINUX_OK / M4_LINUX_FAIL before it).
#   1. make check BUILD_DIR JOBS (build slot) -> runs/m4-gate/check.log, with the commit, dirty state
#      and recomp sha256s around it. --check-log FILE accepts such a log of an earlier m4-gate run
#      instead, if its commit and both recomp sha256s equal this checkout's / build's; the M4 ctest
#      tests are then re-run (ctest -R, build slot) so the artifacts below are this binary's.
#   2-4, 6. tools/m4-gate.py collect (title slot): pad, audio, memory card and interp == translated
#      facts from the M4 tests' artifacts in $BUILD_DIR/linux-check/e2e, memory card persistence re-run.
#   5. tools/doom-gate.sh (strict state, takes its own slots) with the same BUILD_DIR; --reuse-doom
#      imports the existing runs/doom-gate/summary.md instead (must name this commit and recomp sha256
#      and be a full run: Play! and the native rebuild run, fresh builds, strict state; DECISIONS #68).
#      --no-doom skips it (diagnosis only: the verdict is then FAIL). Without the Doom ELFs
#      (`make doom-elf`; never committed, DECISIONS #70) it is skipped the same way.
#   7. Windows: docs/m4-windows.tsv (results recorded on the Windows PC), with commit and staleness per check.
#      --windows-packages also builds every Windows package from this checkout: out/m4-win/<check>.zip,
#      out/m4-win/m4-win.zip (all of them + check-all.ps1), manifest.tsv, SHA256SUMS (and the Doom gate
#      then makes its Windows builds too).
#   8. tools/legal-scan.sh -> LEGAL_OK.
# Prerequisites (once per machine; checked first, the run stops at once with these commands if one
# is missing, unless --reuse-doom / --no-doom): tools/doom-fetch.sh (cache/doom/) and
# make oracle-image (recomp-oracle).
# A dirty checkout is refused unless --allow-dirty; such a run is marked not gating and ends in
# M4_GATE_FAIL whatever the rows say. From a git worktree the main repository's .git is mounted into
# the containers (runs/m4-gate/compose.worktree.yaml) so that git works there.
set -eu
cd "$(dirname "$0")/.."
ALLOW_DIRTY=0; CHECK_LOG=""; REUSE_DOOM=0; WINPKG=0; NO_DOOM=0; OPTS=""
usage() { echo "usage: $0 [--allow-dirty] [--check-log FILE] [--reuse-doom] [--windows-packages] [--no-doom]" >&2; exit 2; }
while [ $# -gt 0 ]; do
    case "$1" in
        --allow-dirty) ALLOW_DIRTY=1 ;;
        --check-log) [ $# -ge 2 ] || usage; CHECK_LOG=$2; OPTS="$OPTS $1 $2"; shift; shift; continue ;;
        --reuse-doom) REUSE_DOOM=1 ;;
        --windows-packages) WINPKG=1 ;;
        --no-doom) NO_DOOM=1 ;;
        *) usage ;;
    esac
    OPTS="$OPTS $1"
    shift
done
BUILD_DIR=${BUILD_DIR:-build}
JOBS=${JOBS:-8}
G=runs/m4-gate
mkdir -p "$G"
fail() { echo "m4-gate: $1"; echo M4_GATE_FAIL; exit 1; }

# --- containers: project name and, from a worktree, the main repository's .git
[ -f .env ] || export COMPOSE_PROJECT_NAME="${COMPOSE_PROJECT_NAME:-ps2recomp}"
if [ -f .git ]; then
    common=$(cd "$(git rev-parse --git-common-dir)" && pwd)
    printf 'services:\n  build:\n    volumes:\n      - %s:%s:ro\n  oracle:\n    volumes:\n      - %s:%s:ro\n' \
        "$common" "$common" "$common" "$common" > "$G/compose.worktree.yaml"
    export COMPOSE_FILE="compose.yaml:$PWD/$G/compose.worktree.yaml"
fi
export MSYS_NO_PATHCONV=1
DC="docker compose run --rm -e BUILD_DIR=$BUILD_DIR"

# --- the Doom ELFs are not committed (DECISIONS #70): without them the Doom gate is skipped
if [ $NO_DOOM = 0 ] && [ $REUSE_DOOM = 0 ] && { [ ! -f tests/elf/bin/doom/doom.elf ] || [ ! -f tests/elf/bin/doom/doomdemo.elf ]; }; then
    echo "m4-gate: tests/elf/bin/doom/*.elf are not built (make doom-elf): Doom gate skipped, as with --no-doom"
    NO_DOOM=1
fi

# --- prerequisites of the Doom gate, checked before anything runs (review N7, DECISIONS #68)
if [ $NO_DOOM = 0 ] && [ $REUSE_DOOM = 0 ]; then
    DGC=$(sed -n 's/^DG_COMMIT=//p' tools/doom-archive-check.sh)
    miss=""
    { [ -f cache/doom/host/freedoom2.wad ] && [ -f "cache/doom/dl/doomgeneric-$DGC.tar.gz" ]; } || \
        miss="$miss
  tools/doom-fetch.sh      # once: Freedoom 0.13.0 and the pinned doomgeneric archive into cache/doom/"
    docker image inspect recomp-oracle >/dev/null 2>&1 || \
        miss="$miss
  make oracle-image        # once per machine (build slot): the Play! oracle image recomp-oracle"
    [ -z "$miss" ] || fail "missing prerequisites of the Doom gate; create them first:$miss"
fi

# --- provenance (DECISIONS #51 B1): HEAD and dirty state, refuse a dirty tree
if git submodule status | grep -q '^-'; then fail "submodules not initialised (git submodule update --init)"; fi
HEAD=$(git rev-parse HEAD)
ST=$(git status --porcelain --ignore-submodules=dirty)
if [ -n "$ST" ]; then
    DIRTY="yes ($(printf '%s\n' "$ST" | wc -l) paths)"
    if [ $ALLOW_DIRTY = 0 ]; then
        printf '%s\n' "$ST" | head -20
        fail "checkout is dirty ($DIRTY): commit first, or --allow-dirty for a run that is not gating"
    fi
    echo "m4-gate: WARNING dirty checkout ($DIRTY), --allow-dirty: the result is not gating"
else
    DIRTY=no
fi
rm -f "$G/run.tsv" "$G/facts.json" "$G/legal.log" "$G/ctest-m4.log" "$G/meta.tsv"
printf 'commit\t%s\ndirty\t%s\nallow_dirty\t%s\nbuild_dir\t%s\noptions\t%s\nstarted\t%s\n' \
    "$HEAD" "$DIRTY" "$ALLOW_DIRTY" "$BUILD_DIR" "${OPTS# }" "$(date -Is)" > "$G/run.tsv"

# --- heavy-work slots (~/work/HEAVY-LOCK.md)
LOCK=""
USE_LOCK=0
if [ -z "${M4_GATE_NOLOCK:-}" ] && [ -f "$HOME/work/heavy-lock.sh" ]; then
    export HEAVY_LOCK_OWNER=${HEAVY_LOCK_OWNER:-grenadine}
    # shellcheck disable=SC1091
    . "$HOME/work/heavy-lock.sh"
    USE_LOCK=1
fi
take() { [ $USE_LOCK = 0 ] || LOCK=$(wait_slot "$1" "recomp: m4-gate $2"); }
release() { [ -z "$LOCK" ] || release_slot "$LOCK" || true; LOCK=""; }
trap 'release' EXIT INT TERM

# --- 1. make check (or a verified earlier log) + recomp sha256s
CHECK_REUSED=0
if [ -z "$CHECK_LOG" ]; then
    CHECK_LOG=$G/check.log
    rm -f "$CHECK_LOG"
    printf 'M4GATE-CHECK commit %s\nM4GATE-CHECK dirty %s\nM4GATE-CHECK build_dir %s\nM4GATE-CHECK started %s\n' \
        "$HEAD" "$DIRTY" "$BUILD_DIR" "$(date -Is)" > "$CHECK_LOG"
    echo "m4-gate: make check BUILD_DIR=$BUILD_DIR JOBS=$JOBS -> $CHECK_LOG"
    take build "make check"
    t0=$(date +%s); st=0
    make check BUILD_DIR="$BUILD_DIR" JOBS="$JOBS" >> "$CHECK_LOG" 2>&1 || st=$?
    release
    printf 'M4GATE-CHECK exit %s\nM4GATE-CHECK seconds %s\n' "$st" "$(( $(date +%s) - t0 ))" >> "$CHECK_LOG"
    tail -n 6 "$CHECK_LOG"
    $DC build python3 tools/m4-gate.py meta | sed -n 's/^\(recomp_sha256\|recomp_check_sha256\) /M4GATE-CHECK \1 /p' >> "$CHECK_LOG"
else
    [ -f "$CHECK_LOG" ] || fail "--check-log $CHECK_LOG: no such file"
    CHECK_REUSED=1
    $DC build python3 tools/m4-gate.py meta
    echo "m4-gate: reusing $CHECK_LOG; re-running the M4 ctest tests"
    take build "ctest M4 tests"
    $DC build sh -c "ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ctest --test-dir $BUILD_DIR/linux-check --output-on-failure -R '^(e2e_pad_script_interp|e2e_pad_script_translated|e2e_audio|e2e_memcard_interp|e2e_memcard_translated|e2e_clock_modes|samples_gate)\$'" \
        > "$G/ctest-m4.log" 2>&1 || true
    release
    tail -n 3 "$G/ctest-m4.log"
fi

# --- 2-4, 6. facts from the M4 test artifacts (+ memory card persistence runs)
take title "collect"
$DC build python3 tools/m4-gate.py collect || echo "m4-gate: collect step failed"
release

# --- 5. Doom gate (strict by default; its own slots)
DOOM=run; DOOM_RC=""
if [ $NO_DOOM = 1 ]; then
    DOOM=skipped
elif [ $REUSE_DOOM = 1 ]; then
    DOOM=reused
else
    W=--no-windows; [ $WINPKG = 0 ] || W=""
    echo "m4-gate: BUILD_DIR=$BUILD_DIR tools/doom-gate.sh $W -> $G/doom-gate.log"
    st=0; BUILD_DIR=$BUILD_DIR tools/doom-gate.sh $W > "$G/doom-gate.log" 2>&1 || st=$?
    DOOM_RC=$st
    tail -n 1 "$G/doom-gate.log"
fi

# --- 8. legal scan of the tree
$DC build sh tools/legal-scan.sh > "$G/legal.log" 2>&1 || true

# --- 7. Windows packages from this checkout
if [ $WINPKG = 1 ]; then
    mkdir -p out/m4-win
    take build "Windows package builds"
    st=0; $DC build python3 tools/m4-gate.py winbuild || st=$?
    release
    if [ $st = 0 ]; then
        take title "Linux reference runs for the Windows packages"
        $DC build python3 tools/m4-gate.py winref || echo "m4-gate: winref step failed"
        release
        $DC -e M4_COMMIT="$HEAD" -e M4_DIRTY="$DIRTY" build python3 tools/m4-gate.py winpkg || echo "m4-gate: winpkg step failed"
    else
        echo "m4-gate: Windows package builds failed (runs/m4-gate/winbuild/*.log)"
    fi
    [ ! -f out/m4-win/SHA256SUMS ] || { echo "m4-gate: Windows packages (out/m4-win/SHA256SUMS):"; cat out/m4-win/SHA256SUMS; }
fi

# --- summary (host: git for the staleness of the Windows rows)
reused_doom=0; [ $DOOM != reused ] || reused_doom=1
python3 tools/m4-gate.py summary check_log="$CHECK_LOG" ctest_log="$G/ctest-m4.log" check_reused=$CHECK_REUSED \
    doom=$DOOM doom_reused=$reused_doom doom_rc="$DOOM_RC"
