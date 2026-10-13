#!/bin/sh
# Oracle smoke test (M3.2): `gmake oracle-smoke` runs this inside recomp-oracle.
# Proves, on legal inputs already in the repo, that the Play! oracle boots bare ELFs, captures
# stdout and frames, is deterministic, and that frame numbers mean what docs/oracle.md says.
# Prints ORACLE_SMOKE_OK on success. Output under runs/oracle-smoke/ (gitignored).
set -eu
cd "$(dirname "$0")/../.."
O=runs/oracle-smoke
rm -rf "$O"
mkdir -p "$O"
fail() { echo "oracle-smoke: FAIL: $*" >&2; exit 1; }
t0=$(date +%s)

# 1. hello.elf: freestanding, SIO TX 0x1000F180 byte stores -> Play!'s stdout.
sh tools/oracle/run.sh tests/elf/bin/hello.elf --frames 5 --out "$O/hello" --timeout 120
cmp "$O/hello/stdout.txt" tests/elf/bin/hello.expected || fail "hello stdout != hello.expected"
echo "oracle-smoke: hello.elf stdout == hello.expected"

# 2. ps2autotests ee/alu: printf -> SIF fileio -> Play!'s IOP ioman stdout.
sh tools/oracle/run.sh tests/elf/bin/autotests/ee/alu.elf --frames 120 --out "$O/alu" --timeout 120
cmp "$O/alu/stdout.txt" tests/elf/bin/autotests/ee/alu.expected || fail "alu stdout != alu.expected"
echo "oracle-smoke: ee/alu.elf stdout == alu.expected (real hardware)"

# 3. ps2sdk graph: one sprite per VBLANK. Play! frame F shows F-2 sprites for F = 3..22,
#    black before (nothing drawn yet) and after (graph_shutdown disables the display).
sh tools/oracle/run.sh tests/elf/bin/samples/graph.elf --frames 2,3,10,22,23 --out "$O/graph" --timeout 120
sh tools/oracle/run.sh tests/elf/bin/samples/graph.elf --frames 10 --out "$O/graph-rerun" --timeout 120
python3 - "$O" <<'EOF' || fail "graph frame checks"
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, "tools/oracle")
import ssim as S
o = sys.argv[1]

def load(p):
    img = S.read_png(p)
    assert img[0] == 640 and img[1] == 448, "%s is %dx%d, want 640x448" % (p, img[0], img[1])
    return img

def lit(img):
    w, h, rows = img
    return sum(1 for r in rows for x in range(w) if r[3 * x] | r[3 * x + 1] | r[3 * x + 2])

f = {n: load("%s/graph/frame_%04d.png" % (o, n)) for n in (2, 3, 10, 22, 23)}
n = {k: lit(v) for k, v in f.items()}
print("oracle-smoke: graph lit pixels per frame:", n)
assert n[2] == 0, "frame 2 should be black"
assert 0 < n[3] < n[10] < n[22], "sprites should accumulate from frame 3 to 22"
assert n[23] == 0, "frame 23 should be black (graph_shutdown)"
rerun = load("%s/graph-rerun/frame_0010.png" % o)
assert rerun[2] == f[10][2], "frame 10 differs between two runs (oracle not deterministic)"
v = S.ssim(f[10], rerun)
assert v == 1.0, "SSIM(frame 10, rerun) = %r" % v
print("oracle-smoke: graph frame 10 deterministic across runs, SSIM 1.000000")
EOF

# 4. oracle v2 (--all-frames): one boot writes frames 1..23, pixel-identical to the v1 boots.
sh tools/oracle/run.sh tests/elf/bin/samples/graph.elf --frames 23 --all-frames --out "$O/graph-v2" --timeout 120
python3 - "$O" <<'EOF' || fail "graph v2 != v1"
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, "tools/oracle")
import ssim as S
o = sys.argv[1]
for n in (2, 3, 10, 22, 23):
    a = S.read_png("%s/graph/frame_%04d.png" % (o, n))
    b = S.read_png("%s/graph-v2/frame_%04d.png" % (o, n))
    assert a == b, "graph frame %d: v2 pixels != v1" % n
print("oracle-smoke: graph v2 (one boot) == v1 (one boot each) at frames 2, 3, 10, 22, 23")
EOF

t1=$(date +%s)
echo "oracle-smoke: $((t1 - t0)) s"
echo ORACLE_SMOKE_OK
