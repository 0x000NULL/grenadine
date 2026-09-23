#!/usr/bin/env python3
"""Unit test for tools/oracle/ssim.py on synthetic images (stdlib only; runs in make check).

Prints SSIM_TEST_OK and exits 0 on success."""
import os
import random
import sys
import tempfile

sys.dont_write_bytecode = True  # no __pycache__ in the source tree
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ssim as S  # noqa: E402

W, H = 64, 48
failures = []


def check(name, cond, detail=""):
    if not cond:
        failures.append("%s %s" % (name, detail))
    print("%-44s %s %s" % (name, "ok" if cond else "FAIL", detail))


def make(fn):
    rows = []
    for y in range(H):
        r = bytearray(W * 3)
        for x in range(W):
            r[x * 3:x * 3 + 3] = bytes(fn(x, y))
        rows.append(r)
    return (W, H, rows)


def pattern(x, y):
    # smooth gradients plus a checkerboard of 4x4 cells: structure at several scales
    c = 60 if ((x // 4) + (y // 4)) % 2 else 0
    return ((x * 3 + c) % 256, (y * 5 + c) % 256, (x * y // 8 + c) % 256)


def shifted(dx):
    return make(lambda x, y: pattern(max(0, x - dx), y))


def blurred(img):
    w, h, rows = img
    out = []
    for y in range(h):
        r = bytearray(w * 3)
        for x in range(w):
            for c in range(3):
                acc = 0
                k = 0
                for yy in (y - 1, y, y + 1):
                    for xx in (x - 1, x, x + 1):
                        if 0 <= yy < h and 0 <= xx < w:
                            acc += rows[yy][xx * 3 + c]
                            k += 1
                r[x * 3 + c] = acc // k
        out.append(r)
    return (w, h, out)


base = make(pattern)

# 1. identical -> exactly 1.0 (luma and rgb)
v = S.ssim(base, base)
check("identical luma == 1.0", v == 1.0, "%.9f" % v)
v = S.ssim(base, base, "rgb")
check("identical rgb == 1.0", v == 1.0, "%.9f" % v)

# 2. PNG round trip through write_png/read_png is lossless and still 1.0
tmp = tempfile.mkdtemp(prefix="ssim_test_")
pa = os.path.join(tmp, "a.png")
pb = os.path.join(tmp, "b.png")
S.write_png(pa, *base)
back = S.read_png(pa)
check("png round trip lossless", back[2] == base[2])

# 3. degradations: strictly below 1, ordered sensibly
s1 = S.ssim(base, shifted(1))
s3 = S.ssim(base, shifted(3))
sb = S.ssim(base, blurred(base))
check("shift 1px < 1", s1 < 1.0, "%.6f" % s1)
check("shift 3px < shift 1px", s3 < s1, "%.6f < %.6f" % (s3, s1))
check("3x3 blur < 1", sb < 1.0, "%.6f" % sb)
rng = random.Random(1234)
noise = (W, H, [bytearray(rng.randrange(256) for _ in range(W * 3)) for _ in range(H)])
sn = S.ssim(base, noise)
check("uniform noise < 0.2", sn < 0.2, "%.6f" % sn)

# 4. symmetry
check("symmetric", S.ssim(base, blurred(base)) == S.ssim(blurred(base), base))

# 5. closed form: constant grey images a and b have zero variance, so
#    SSIM = (2ab + C1) / (a^2 + b^2 + C1) per window (the C2 term is C2/C2 = 1).
a_val, b_val = 100, 120
ca = make(lambda x, y: (a_val,) * 3)
cb = make(lambda x, y: (b_val,) * 3)
c1 = (S.K1 * 255) ** 2
want = (2 * a_val * b_val + c1) / (a_val ** 2 + b_val ** 2 + c1)
got = S.ssim(ca, cb, "rgb")
check("constant images closed form (rgb)", abs(got - want) < 1e-12, "%.12f vs %.12f" % (got, want))
# luma of a grey pixel v is 1000*v exactly, with L scaled to 255000: same value
got = S.ssim(ca, cb, "luma")
check("constant images closed form (luma)", abs(got - want) < 1e-12, "%.12f vs %.12f" % (got, want))

# 6. CLI: exit codes and --min, via the files written above
S.write_png(pb, *blurred(base))
rc_same = S.main(["ssim.py", pa, pa, "--min", "0.97"])
rc_low = S.main(["ssim.py", pa, pb, "--min", "0.9999"])
check("cli identical passes --min 0.97", rc_same == 0)
check("cli blurred fails --min 0.9999", rc_low == 1)
small = os.path.join(tmp, "small.png")
S.write_png(small, 16, 16, [bytearray(48) for _ in range(16)])
check("cli size mismatch -> 2", S.main(["ssim.py", pa, small]) == 2)
check("cli --crop 16x16 -> 0", S.main(["ssim.py", pa, small, "--crop", "16x16"]) == 0)

for f in os.listdir(tmp):
    os.remove(os.path.join(tmp, f))
os.rmdir(tmp)

if failures:
    print("SSIM_TEST_FAILED: %d" % len(failures))
    sys.exit(1)
print("SSIM_TEST_OK")
