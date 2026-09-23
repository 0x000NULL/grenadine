#!/usr/bin/env bash
# tools/eval_ps2recomp.sh -- day-1 evaluation of ran-j/PS2Recomp (STATUS.md #19 -> DECISIONS.md #5).
#
# Reproduces the evaluation from a clean clone, entirely inside the recomp-build container.
# NOTHING from PS2Recomp is copied into this repo: the clone, build trees, generated code and logs
# all live in the named volume under /work/build (eval-ps2recomp*, eval-logs). License undecided.
#
# Usage (host, repo root):   docker compose run --rm build tools/eval_ps2recomp.sh [step ...]
#   steps: clone | clang | mingw | probe | all (default: all, in that order)
# Logs:   /work/build/eval-logs/{clang-configure,clang-build,mingw-configure,mingw-build,probe}.log
#
# Findings this script reproduces (2026-09-22, upstream commit pinned below):
#   clang-18  : builds with 0 source patches, once the X11/GL dev packages upstream CI installs are present.
#   mingw-w64 : see mingw-build.log (NINJA_RC) and the patch block in step_mingw (empty == 0 patched lines).
#   probe     : hello_sym.elf translates (4/4 fns, 0 unhandled); a 4-line runtime hook routes 0x1000F180
#               byte stores to a host file and 0x1000FFF0 word stores to process exit.
#
# Builds never overlap (mingw uses -j4): two 6-way builds at once OOM'd the 16 GB Docker VM on 2026-09-22.

set -uo pipefail

PS2RECOMP_URL="https://github.com/ran-j/PS2Recomp"
PS2RECOMP_COMMIT="75d729ce40d7eed9649fd4bb05628dee520f3d0c"   # 2026-09-19 "Feature/iop emulator (#244)"
BUILD_ROOT="/work/build"
SRC="$BUILD_ROOT/eval-ps2recomp"           # clean upstream clone (only upstream-fix patches, if any)
PROBE_WT="$BUILD_ROOT/eval-ps2recomp-probe" # git worktree for the hello probe (generated code + hooks)
LOGS="$BUILD_ROOT/eval-logs"
HELLO_ELF="/work/tests/elf/bin/hello_sym.elf"
HELLO_EXPECTED="/work/tests/elf/bin/hello.expected"

if [ -z "${RECOMP_IN_CONTAINER:-}" ]; then
    # Host side: forward into the container exactly like the Makefile does.
    exec docker compose run --rm build bash tools/eval_ps2recomp.sh "$@"
fi

mkdir -p "$LOGS"

# The recomp-build image deliberately has no X11/GL: recomp itself never needs them. PS2Recomp's
# runtime links raylib, whose GLFW needs the same packages upstream CI installs (ubuntu-latest).
# Xvfb + Mesa llvmpipe give the probe a headless GL context. Package list == environment, not a patch.
install_host_packages() {
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends \
        libgl-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev pkg-config \
        xvfb libgl1-mesa-dri libglx-mesa0 > "$LOGS/apt.log" 2>&1
    echo "APT_RC=$?"
}

patched_lines() { # count +/- lines of a diff, excluding file headers
    grep -E '^[+-]' | grep -vE '^(\+\+\+|---)' | wc -l
}

step_clone() {
    echo "== step 1: clone =="
    rm -rf "$SRC" "$PROBE_WT"
    git clone --recurse-submodules "$PS2RECOMP_URL" "$SRC"
    git -C "$SRC" checkout --quiet "$PS2RECOMP_COMMIT"
    echo "HEAD=$(git -C "$SRC" rev-parse HEAD)  date=$(git -C "$SRC" log -1 --format=%cI)  submodules=$(git -C "$SRC" submodule status | wc -l)"
}

step_clang() {
    echo "== step 3: clang-18 configure + build (log: $LOGS/clang-build.log) =="
    install_host_packages
    cd "$SRC"
    # Upstream-fix patches for clang would go here as heredoc `git apply` blocks. None were needed.
    {
        date -u
        cmake -S . -B out-clang -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
            -DPS2X_BUILD_STUDIO=OFF -DPS2X_ENABLE_FFMPEG=OFF
        echo "CONFIGURE_RC=$?"
        ninja -C out-clang
        echo "NINJA_RC=$?"
        date -u
    } > "$LOGS/clang-build.log" 2>&1
    grep -E "CONFIGURE_RC|NINJA_RC" "$LOGS/clang-build.log"
    echo "clang: errors=$(grep -c 'error:' "$LOGS/clang-build.log") patched_lines=$(git diff | patched_lines)"
    # Upstream unit tests need a GL context for the raylib-linked runtime.
    timeout 600 xvfb-run -a ./out-clang/ps2xTest/ps2x_tests > "$LOGS/clang-tests.log" 2>&1
    echo "TESTS_RC=$?  $(tail -1 "$LOGS/clang-tests.log")"
}

step_mingw() {
    echo "== step 4: mingw-w64 cross configure + build (log: $LOGS/mingw-build.log) =="
    cd "$SRC"
    # The only mingw break at the pinned commit: ps2x_tests.exe link flag lacks the -Wl, prefix
    # (ps2xTest/CMakeLists.txt:93). One line changed; everything else cross-built untouched.
    sed -i 's|"--stack,8388608"|"-Wl,--stack,8388608"|' ps2xTest/CMakeLists.txt
    {
        date -u
        cmake -S . -B out-mingw -G Ninja -DCMAKE_SYSTEM_NAME=Windows \
            -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ \
            -DPS2X_BUILD_STUDIO=OFF -DPS2X_ENABLE_FFMPEG=OFF
        echo "CONFIGURE_RC=$?"
        ninja -C out-mingw -j4 -k 0
        echo "NINJA_RC=$?"
        date -u
    } > "$LOGS/mingw-build.log" 2>&1
    grep -E "CONFIGURE_RC|NINJA_RC" "$LOGS/mingw-build.log"
    echo "mingw: FAILED_steps=$(grep -c '^FAILED:' "$LOGS/mingw-build.log") errors=$(grep -c 'error:' "$LOGS/mingw-build.log") patched_lines=$(git diff | patched_lines)"
    ls -la out-mingw/ps2xRecomp/ps2_recomp.exe out-mingw/ps2xAnalyzer/ps2_analyzer.exe \
          out-mingw/ps2xRuntime/ps2EntryRunner.exe out-mingw/ps2xTest/ps2x_tests.exe 2>&1
}

step_probe() {
    echo "== step 5: translator probe on hello_sym.elf (log: $LOGS/probe.log) =="
    install_host_packages
    cd "$SRC"
    rm -rf probe && mkdir -p probe/gen && cp "$HELLO_ELF" probe/
    ( cd probe && ../out-clang/ps2xAnalyzer/ps2_analyzer hello_sym.elf cfg.toml ) > "$LOGS/probe-analyzer.log" 2>&1
    echo "ANALYZER_RC=$?"
    sed -i -E "s#^output = .*#output = \"$SRC/probe/gen\"#" probe/cfg.toml
    ( cd probe && ../out-clang/ps2xRecomp/ps2_recomp cfg.toml ) > "$LOGS/probe-recomp.log" 2>&1
    echo "RECOMP_RC=$?"
    grep -E "Functions processed|Unhandled instructions|Warnings" "$LOGS/probe-recomp.log"

    # Build the runtime in a separate worktree so the upstream tree stays pristine for the diffs above.
    git worktree remove --force "$PROBE_WT" 2>/dev/null || true
    rm -rf "$PROBE_WT"
    git worktree add --quiet "$PROBE_WT" HEAD
    cd "$PROBE_WT"
    # Generated output goes where the runtime's CMake globs pick it up ("build generated output and
    # link with ps2xRuntime"): register_functions.cpp is replaced, the two headers join the include path.
    cp "$SRC"/probe/gen/*.cpp ps2xRuntime/src/runner/
    cp "$SRC"/probe/gen/*.h   ps2xRuntime/include/
    # The only runtime patch (4 lines): SIO TX byte -> host file/stdout, exit register -> process exit.
    sed -i -E '/^void PS2Runtime::Store8\(uint8_t \*rdram, R5900Context \*ctx, uint32_t vaddr, uint8_t value\)$/{n;s|^\{$|{\n    if (vaddr == 0x1000F180u) { static FILE *guestOut = std::getenv("PS2X_GUEST_OUT") ? std::fopen(std::getenv("PS2X_GUEST_OUT"), "wb") : stdout; std::fputc(value, guestOut); std::fflush(guestOut); return; } // eval probe: SIO TX -> host|}' ps2xRuntime/src/lib/ps2_runtime.cpp
    sed -i -E '/^void PS2Runtime::Store32\(uint8_t \*rdram, R5900Context \*ctx, uint32_t vaddr, uint32_t value\)$/{n;s|^\{$|{\n    if (vaddr == 0x1000FFF0u) { std::fflush(nullptr); std::_Exit(static_cast<int>(value)); } // eval probe: exit register|}' ps2xRuntime/src/lib/ps2_runtime.cpp
    sed -i '0,/^#include/s|^#include|#include <cstdio>\n#include <cstdlib>\n#include|' ps2xRuntime/src/lib/ps2_runtime.cpp
    git diff -- ps2xRuntime/src/lib/ps2_runtime.cpp > "$LOGS/probe-runtime.patch"
    echo "PROBE_PATCH_LINES=$(patched_lines < "$LOGS/probe-runtime.patch")"
    {
        cmake -S . -B out -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
            -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_RECOMP=OFF \
            -DPS2X_ENABLE_FFMPEG=OFF -DPS2X_ENABLE_DEBUG_UI=OFF \
            -DPS2X_ENABLE_RUNTIME_LOGS=OFF -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF \
            -DFETCHCONTENT_SOURCE_DIR_RAYLIB="$SRC/out-clang/_deps/raylib-src"
        echo "PROBE_CONFIGURE_RC=$?"
        ninja -C out ps2EntryRunner
        echo "PROBE_NINJA_RC=$?"
    } > "$LOGS/probe.log" 2>&1
    grep -E "PROBE_CONFIGURE_RC|PROBE_NINJA_RC" "$LOGS/probe.log"

    cd "$SRC/probe" && rm -f guest.out
    PS2X_GUEST_OUT="$SRC/probe/guest.out" timeout 120 xvfb-run -a -s "-screen 0 1280x720x24" \
        "$PROBE_WT/out/ps2xRuntime/ps2EntryRunner" "$SRC/probe/hello_sym.elf" > runner.log 2>&1
    echo "RUN_RC=$?"
    echo "--- guest.out ---"; cat guest.out 2>/dev/null
    if cmp -s guest.out "$HELLO_EXPECTED"; then echo "HELLO_MATCH=yes"; else echo "HELLO_MATCH=no"; diff guest.out "$HELLO_EXPECTED"; fi
}

steps=("$@"); [ ${#steps[@]} -eq 0 ] && steps=(all)
for s in "${steps[@]}"; do
    case "$s" in
        clone) step_clone ;;
        clang) step_clang ;;
        mingw) step_mingw ;;
        probe) step_probe ;;
        all)   step_clone; step_clang; step_mingw; step_probe ;;
        *) echo "unknown step: $s (clone|clang|mingw|probe|all)"; exit 2 ;;
    esac
done
echo "EVAL_DONE"
