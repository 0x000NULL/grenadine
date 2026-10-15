#!/usr/bin/env python3
"""M3 SSIM gate over the gsKit examples (STATUS.md M3.6, docs/gskit-status.md). Python 3 stdlib.

Driven by tools/gskit-gate.sh, which runs each step in the right container:

  gskit-gate.py recomp  <mode> [--jobs N] [--timeout S] NAME...   (build container)
      build each example with recomp (mode interp: --rounds 1 --no-translate; translated: the
      normal profile loop) and run it headless --frames 125 --deterministic with a fresh copy of
      tests/elf/bin/gskit/host/<name>, dumping frames 1..125 to runs/gskit-gate/<mode>/<name>/recomp
  gskit-gate.py oracle  NAME...                                   (oracle container)
      Play! frames 1..126 in one boot (tools/oracle/run.sh --all-frames) into
      runs/gskit-gate/oracle/<name>/, skipped when its KEY (ELF sha256, host dir hash, Play! patch
      set, frame count) matches
  gskit-gate.py compare <mode> [--jobs N] [--stride K] NAME...    (either container)
      luma SSIM of recomp frame N vs Play! frame N+offset over 120 frames, offset = Play!'s first
      non-flat frame minus recomp's when in [-3, +5], else +1 (docs/oracle.md "Frame alignment"),
      per-example region/skip from tools/gskit-gate.tsv; writes runs/gskit-gate/<mode>/summary.tsv
      and summary.md. --stride > 1 is for quick looks only and marks the result as not a gate result.
"""
import hashlib
import multiprocessing
import os
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools", "oracle"))
import ssim as S  # noqa: E402

GSKIT = os.path.join(ROOT, "tests", "elf", "bin", "gskit")
RUNS = os.path.join(ROOT, "runs", "gskit-gate")
FRAMES = 120
THRESHOLD = 0.97
# Onset alignment (DECISIONS #36): the offset is Play!'s first non-flat frame minus recomp's,
# accepted in [OFF_MIN, OFF_MAX], else the bare-ELF rule +1 (docs/oracle.md "Frame alignment").
# Both sides run PAD frames past FRAMES so every offset in range still compares FRAMES frames.
OFF_MIN, OFF_MAX, DEFAULT_OFF = -3, 5, 1
PAD = 5
RUN_FRAMES = FRAMES + PAD
ALL = ["alpha", "atlas", "basic", "bigtex", "clut", "clutcsm", "coverflow", "cube", "fb", "fhdbg",
       "font", "fontm", "hires", "modetest", "modetesthires", "pixelperfect", "png-texture",
       "texstream", "textures", "vsync"]


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def host_dir(name):
    d = os.path.join(GSKIT, "host", name)
    return d if os.path.isdir(d) else None


def tree_hash(d):
    h = hashlib.sha256()
    if d:
        for base, dirs, files in sorted(os.walk(d)):
            dirs.sort()
            for f in sorted(files):
                p = os.path.join(base, f)
                h.update(("%s %s\n" % (os.path.relpath(p, d), sha256_file(p))).encode())
    return h.hexdigest()


def fresh_host_copy(name):
    tmp = tempfile.mkdtemp(prefix="gskit-host-")
    src = host_dir(name)
    if src:
        shutil.copytree(src, tmp, dirs_exist_ok=True)
    return tmp


def frame_path(d, n):
    return os.path.join(d, "frame_%04d.png" % n)


def write_kv(path, kv):
    with open(path, "w") as f:
        for k, v in kv.items():
            f.write("%s\t%s\n" % (k, v))


def read_kv(path):
    try:
        with open(path) as f:
            return dict(l.rstrip("\n").split("\t", 1) for l in f if "\t" in l)
    except OSError:
        return {}


# ------------------------------------------------------------------ recomp side
def recomp_one(name, mode, recomp, build_root, timeout):
    res = os.path.join(RUNS, mode, name)
    dump = os.path.join(res, "recomp")
    shutil.rmtree(res, ignore_errors=True)
    os.makedirs(dump)
    elf = os.path.join(GSKIT, name + ".elf")
    cmd = [recomp, "build", elf, "--platform", "ps2", "--target", "x86_64-linux", "--out", build_root,
           "--no-package"]
    # Interp: one round whose profile run only has to start (nothing is translated from its trace),
    # so one frame keeps slow examples (vsync) far from the profile run's 120 s cap. The gate's own
    # 120-frame run below is never shortened.
    cmd += ["--rounds", "1", "--no-translate", "--profile-frames", "1"] if mode == "interp" else \
        ["--profile-frames", str(FRAMES)]
    if os.environ.get("RECOMP_JOBS"):  # ninja cap of the emitted-code build (recomp build default 3)
        cmd += ["--jobs", os.environ["RECOMP_JOBS"]]
    build_hd = fresh_host_copy(name)  # every profile run reads the assets (build --host-dir, M3.5c)
    cmd += ["--host-dir", build_hd]
    st = {"name": name, "mode": mode}
    t0 = time.time()
    with open(os.path.join(res, "build.log"), "w") as log:
        try:
            st["build_rc"] = subprocess.call(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
        except subprocess.TimeoutExpired:
            st["build_rc"] = "timeout"
    shutil.rmtree(build_hd, ignore_errors=True)
    st["build_s"] = "%.1f" % (time.time() - t0)
    binary = os.path.join(build_root, name, "x86_64-linux", name)
    if st["build_rc"] != 0 or not os.path.exists(binary):
        st["run_rc"] = "-"
    else:
        hd = fresh_host_copy(name)
        run = [binary, "--headless", "--frames", str(run_frames(name)), "--deterministic", "--host-dir", hd,
               "--dump-dir", dump]
        if TABLE.get(name, ("", "", "play"))[2] != "play":  # window only: 120 PNGs of 860 kB per example is enough
            run += ["--dump-frames", dump_list(name)]
        if mode == "interp":
            run.insert(2, "--no-translate")
        t0 = time.time()
        with open(os.path.join(res, "stdout.txt"), "w") as o, open(os.path.join(res, "stderr.txt"), "w") as e:
            try:
                st["run_rc"] = subprocess.call(run, cwd=hd, stdout=o, stderr=e, timeout=timeout)
            except subprocess.TimeoutExpired:
                st["run_rc"] = "timeout"
        st["run_s"] = "%.1f" % (time.time() - t0)
        shutil.rmtree(hd, ignore_errors=True)
    first = TABLE.get(name, ("", "", "", 1))[3]
    st["frames_drawn"] = sum(os.path.exists(frame_path(dump, n)) for n in range(first, run_frames(name) + 1))
    write_kv(os.path.join(res, "recomp.tsv"), st)
    print("%-14s build=%s run=%s frames=%d (%ss)" % (name, st["build_rc"], st["run_rc"],
                                                     st["frames_drawn"], st.get("run_s", "-")), flush=True)


def cmd_recomp(mode, names, jobs, timeout):
    recomp = os.environ.get("RECOMP", "/work/build/linux-release/recomp")
    build_root = os.environ.get("GATE_BUILD", "/work/build/gskit-gate/" + mode)
    if not os.path.exists(recomp):
        sys.exit("gskit-gate: no recomp at %s (set RECOMP)" % recomp)
    with ThreadPoolExecutor(jobs) as ex:
        list(ex.map(lambda n: recomp_one(n, mode, recomp, build_root, timeout), names))


# ------------------------------------------------------------------ oracle side
def oracle_key(name):
    pset = hashlib.sha256()
    for p in ["docker/oracle.Dockerfile"] + sorted(
            "docker/oracle/" + f for f in os.listdir(os.path.join(ROOT, "docker", "oracle"))):
        pset.update(open(os.path.join(ROOT, p), "rb").read())
    return {"elf_sha256": sha256_file(os.path.join(GSKIT, name + ".elf")),
            "host_dir_sha256": tree_hash(host_dir(name)),
            "play_patchset_sha256": pset.hexdigest(),
            "frames": str(RUN_FRAMES + 1)}


def cmd_oracle(names, timeout):
    for name in names:
        if TABLE.get(name, ("", "", "play"))[2] != "play":
            print("%-14s oracle skipped (reference %s)" % (name, TABLE[name][2]), flush=True)
            continue
        out = os.path.join(RUNS, "oracle", name)
        key = oracle_key(name)
        if read_kv(os.path.join(out, "KEY")) == key and os.path.exists(frame_path(out, RUN_FRAMES + 1)):
            print("%-14s oracle cached" % name, flush=True)
            continue
        shutil.rmtree(out, ignore_errors=True)
        hd = fresh_host_copy(name)
        t0 = time.time()
        rc = subprocess.call(["sh", os.path.join(ROOT, "tools", "oracle", "run.sh"),
                              os.path.join(GSKIT, name + ".elf"), "--frames", str(RUN_FRAMES + 1),
                              "--all-frames", "--host-dir", hd, "--timeout", str(timeout), "--out", out])
        shutil.rmtree(hd, ignore_errors=True)
        if rc == 0:
            write_kv(os.path.join(out, "KEY"), key)  # only a complete run becomes a cache entry
        print("%-14s oracle run.sh exit %d (%.1fs)" % (name, rc, time.time() - t0), flush=True)


# ------------------------------------------------------------------ comparison
def load_table():
    table = {}
    p = os.path.join(ROOT, "tools", "gskit-gate.tsv")
    for line in open(p):
        f = line.rstrip("\n").split("\t")
        if not line.strip() or line.startswith("#") or f[0] == "name":
            continue
        if len(f) < 3 or not f[2].strip():
            sys.exit("%s: every row needs name, region, decision ref: %r" % (p, line))
        f += [""] * (6 - len(f))
        table[f[0]] = (f[1], f[2], f[3] or "play", int(f[4] or 1))
        if f[5]:
            SETTLE[f[0]] = int(f[5])
    return table


SETTLE = {}  # name -> K: the first K recomp frames of each video mode are not gated (DECISIONS #44)
TABLE = load_table()


def run_frames(name):
    """Frames the recomp run goes to: the compared window (FRAMES from `first`) plus PAD."""
    return TABLE.get(name, ("-", "", "play", 1))[3] - 1 + RUN_FRAMES


def dump_list(name):
    """--dump-frames for an example that is not compared with Play!: only its window."""
    first = TABLE[name][3]
    return ",".join(str(n) for n in range(first, first + FRAMES))


def region(img, spec):
    if spec in ("", "-"):
        return img
    x, y, w, h = (int(v) for v in spec.split(","))
    _, _, rows = img
    return w, h, [r[x * 3:(x + w) * 3] for r in rows[y:y + h]]


def is_flat(path):
    w, _, rows = S.read_png(path)
    px = bytes(rows[0][:3])
    return all(r == px * w for r in rows)


def onset(d, last):
    """First frame (1..last) that is not one flat colour: the first picture the guest shows."""
    for n in range(1, last + 1):
        p = frame_path(d, n)
        if not os.path.exists(p):
            return None
        if not is_flat(p):
            return n
    return None


def colour_onset(d, last):
    """First frame (1..last) whose flat colour differs from frame 1's: the first change of picture
    of a guest that never shows anything but flat colours (DECISIONS #43)."""
    c0 = None
    for n in range(1, last + 1):
        p = frame_path(d, n)
        if not os.path.exists(p):
            return None
        c = bytes(S.read_png(p)[2][0][:3])
        if c0 is None:
            c0 = c
        elif c != c0:
            return n
    return None


def png_size(path):
    with open(path, "rb") as f:
        h = f.read(24)
    return int.from_bytes(h[16:20], "big"), int.from_bytes(h[20:24], "big")


def settle_frames(rdir, k, frames):
    """The first k of `frames` (recomp frame numbers) in each video mode: a mode starts at frame 1
    and at every frame whose canvas size differs from the frame before (DECISIONS #44)."""
    if not k:
        return []
    out, left, prev = [], 0, None
    for n in range(1, max(frames, default=0) + 1):
        p = frame_path(rdir, n)
        size = png_size(p) if os.path.exists(p) else None
        if n == 1 or size != prev:
            left = k
        prev = size
        if left:
            left -= 1
            if n in frames:
                out.append(n)
    return out


def offset_for(rdir, odir):
    r, o = onset(rdir, RUN_FRAMES), onset(odir, RUN_FRAMES + 1)
    if r is None and o is None:  # neither side shows a picture: align on the first colour change
        r, o = colour_onset(rdir, RUN_FRAMES), colour_onset(odir, RUN_FRAMES + 1)
        if r is not None and o is not None and OFF_MIN <= o - r <= OFF_MAX:
            return o - r, "no picture on either side: offset from the first colour change (recomp %d / Play! %d)" % (r, o)
        r = o = None
    if r is None or o is None:
        return DEFAULT_OFF, "onset recomp %s / Play! %s: offset +1" % (r or "-", o or "-")
    if not OFF_MIN <= o - r <= OFF_MAX:
        return DEFAULT_OFF, "onset offset %+d outside [%d, %+d]: offset +1" % (o - r, OFF_MIN, OFF_MAX)
    return o - r, ""


# ------------------------------------------------------------------ non-Play! references (DECISIONS #41)
GOLDEN = os.path.join(ROOT, "tests", "golden", "gskit")
REF_IMAGES = {}  # "analytic:<name>" -> [(w, h, rows)], filled before the SSIM pool forks


def read_golden(name):
    try:
        with open(os.path.join(GOLDEN, name + ".sha256")) as f:
            return {int(a): b for a, b in (l.split() for l in f if l.strip())}
    except OSError:
        return {}


def write_golden(name, hashes):
    os.makedirs(GOLDEN, exist_ok=True)
    with open(os.path.join(GOLDEN, name + ".sha256"), "w") as f:
        for n in sorted(hashes):
            f.write("%d %s\n" % (n, hashes[n]))


def _taps(n, m):
    """The display resample's taps (platforms/ps2/src/gs/display.cpp taps()): (i0, i1, weight of i1)."""
    t = []
    for k in range(m):
        num = (2 * k + 1) * n - m
        i0, rem = (num // (2 * m), num % (2 * m)) if num > 0 else (0, 0)
        if i0 >= n - 1:
            i0, rem = n - 1, 0
        t.append((i0, min(i0 + 1, n - 1), rem / (2.0 * m)))
    return t


def resample(w, h, rows, W=640, H=448):
    """display_frame's bilinear resample of an RGB picture (rows of w*3 bytes), in floats."""
    tx = _taps(w, W)
    out = []
    for j0, j1, fy in _taps(h, H):
        a, b = rows[j0], rows[j1]
        col = [p + (q - p) * fy for p, q in zip(a, b)] if fy else a
        o = bytearray(W * 3)
        for x, (i0, i1, fx) in enumerate(tx):
            for c in range(3):
                p = col[3 * i0 + c]
                o[3 * x + c] = int(p + (col[3 * i1 + c] - p) * fx + 0.5)
        out.append(o)
    return W, H, out


def _analytic_modetesthires():
    """modetesthires (720p, CT16S, dithering on): one sprite of gsKit's texture t[j][i] = j * i
    (320 x 240 CT32, bilinear, clamp) stretched over the 1280 x 720 picture, quantised to 5 bits
    per channel with the DIMX matrix gsKit sets (4,2,5,3, 0,6,1,7, 5,3,4,2, 1,7,0,6 with [15]
    left 0, 3-bit signed)."""
    dim = [v if v < 4 else v - 8 for v in (4, 2, 5, 3, 0, 6, 1, 7, 5, 3, 4, 2, 1, 7, 0, 6)]
    dim[15] = 0
    W, H, TW, TH = 1280, 720, 320, 240

    def axis(n, tn):
        r = []
        for k in range(n):
            t = (k + 0.5) * tn / n - 0.5
            i = int(t // 1)
            r.append((min(max(i, 0), tn - 1), min(max(i + 1, 0), tn - 1), t - i))
        return r
    ax, ay = axis(W, TW), axis(H, TH)
    texrows = [[(i * j) for i in range(TW)] for j in range(TH)]
    rows = []
    for y in range(H):
        j0, j1, fy = ay[y]
        r0, r1 = texrows[j0], texrows[j1]
        o = bytearray(W * 3)
        for x in range(W):
            i0, i1, fx = ax[x]
            d = dim[(y & 3) * 4 + (x & 3)]
            for c, sh in enumerate((0, 8, 16)):
                p = ((r0[i0] >> sh) & 255) * (1 - fx) + ((r0[i1] >> sh) & 255) * fx
                q = ((r1[i0] >> sh) & 255) * (1 - fx) + ((r1[i1] >> sh) & 255) * fx
                v = min(max(int(p + (q - p) * fy + 0.5) + d, 0), 255)
                o[3 * x + c] = v & 0xF8
        rows.append(o)
    return [resample(W, H, rows)]


def _card_native(label, seed):
    """A 1920 x 1080 test card (tools/gskit-assets.py) as the 1080i example shows it: converted by
    gsKit_texture_to_psm16 (5 bits, matrix -4,2,-3,3, 0,-2,1,-1, -3,3,-4,2, 1,-1,0,-2), interlaced
    frame layout (even lines first, and the first half is what the display reads, DECISIONS #39)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("gskit_assets", os.path.join(ROOT, "tools", "gskit-assets.py"))
    A = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(A)
    cv = A.test_card(1920, 1080, label, seed)
    dim = (-4, 2, -3, 3, 0, -2, 1, -1, -3, 3, -4, 2, 1, -1, 0, -2)
    rows = []
    for y in range(0, 1080, 2):
        d = dim[(y & 3) * 4:(y & 3) * 4 + 4]
        row = cv.px[y * 1920 * 3:(y + 1) * 1920 * 3]
        rows.append(bytearray(min(max(v + d[(k // 3) & 3], 0), 255) & 0xF8 for k, v in enumerate(row)))
    return resample(1920, 540, rows)


def _analytic_fhdbg():
    return [_card_native("FHD BACKGROUND %d" % n, 2 + n) for n in (1, 2, 3)]


def _analytic_hires():
    return [_card_native("HIRES 1920X1080", 7)]


ANALYTIC = {"modetesthires": _analytic_modetesthires, "fhdbg": _analytic_fhdbg, "hires": _analytic_hires}


def prepare_references(kinds):
    for k in sorted(kinds):
        if k.startswith("analytic:") and k not in REF_IMAGES:
            t0 = time.time()
            REF_IMAGES[k] = ANALYTIC[k.split(":", 1)[1]]()
            print("reference %s: %.1fs" % (k, time.time() - t0), flush=True)


def pair_ssim(args):
    a, b, spec = args
    if b[0] == "golden":  # recorded frame hash: identical or not
        return (1.0 if sha256_file(a) == b[1] else 0.0), False
    if b[0] == "ref":  # analytic picture(s): the best match of the candidates
        ia = region(S.read_png(a), spec)
        cands = [region(c, spec) for c in REF_IMAGES[b[1]]]
        if ia[:2] != cands[0][:2]:
            return "%dx%d vs %dx%d" % (ia[0], ia[1], cands[0][0], cands[0][1])
        return max(S.ssim(ia, c, "luma") for c in cands), False
    ia, ib = region(S.read_png(a), spec), region(S.read_png(b), spec)
    if ia[:2] != ib[:2]:
        return "%dx%d vs %dx%d" % (ia[0], ia[1], ib[0], ib[1])  # e.g. a mode switch only one side made
    px = bytes(ib[2][0][:3])
    blank = all(r == px * ib[0] for r in ib[2])  # Play! frame is one flat colour
    if ia == ib:
        return 1.0, blank  # identical pixels: SSIM is exactly 1.0 by definition (docs/oracle.md)
    return S.ssim(ia, ib, "luma"), blank


def exited_at(name, mode, st):
    """VBLANKs reached when the recomp run ended by the program returning from main (exit 0
    before --frames was reached), provided Play!'s stdout ends the same way; else None."""
    res = os.path.join(RUNS, mode, name)
    try:
        err = open(os.path.join(res, "stderr.txt"), errors="replace").read()
        out = open(os.path.join(res, "stdout.txt"), errors="replace").read().splitlines()
        ref = open(os.path.join(RUNS, "oracle", name, "stdout.txt"), errors="replace").read().splitlines()
    except OSError:
        return None
    drawn = int(st.get("frames_drawn", "0"))
    if st.get("run_rc") != "0" or not 0 < drawn < RUN_FRAMES or "--frames %d reached" % RUN_FRAMES in err:
        return None
    # Same number of lines: the counts in vsync's lines differ (Play! does not model GS time).
    return drawn if out and len(ref) == len(out) else None


def cmd_compare(mode, names, jobs, stride):
    table = TABLE
    rows, uniq, gold_new = {}, {}, {}
    prepare_references({r[2] for n in names for r in [table.get(n, ("", "", "play", 1))]})
    for name in names:
        rdir = os.path.join(RUNS, mode, name, "recomp")
        odir = os.path.join(RUNS, "oracle", name)
        spec, ref, kind, first = table.get(name, ("-", "", "play", 1))
        rows[name] = {"spec": spec, "ref": ref, "pairs": {}, "off": DEFAULT_OFF, "offnote": "", "n0": first, "kind": kind}
        if kind != "play":  # DECISIONS #33(b): a reference that is not Play!'s, frames compared as they are
            rows[name]["off"] = 0
            gold = read_golden(name) if kind == "golden" else {}
            for n in range(first, first + FRAMES, stride):
                a = frame_path(rdir, n)
                if not os.path.exists(a):
                    continue
                if kind == "golden" and not gold:
                    gold_new.setdefault(name, {})[n] = sha256_file(a)
                    continue
                b = ("golden", gold.get(n, "-")) if kind == "golden" else ("ref", kind)
                k = (sha256_file(a), b, spec)
                rows[name]["pairs"][n] = k
                uniq.setdefault(k, (a, b, spec))
            continue
        if spec == "skip" or not os.path.exists(os.path.join(odir, "KEY")):
            continue
        off, rows[name]["offnote"] = offset_for(rdir, odir)
        rows[name]["off"] = off
        n0 = rows[name]["n0"] = max(1, 1 - off)  # first recomp frame whose Play! partner exists
        for n in range(n0, n0 + FRAMES, stride):
            a, b = frame_path(rdir, n), frame_path(odir, n + off)
            if os.path.exists(a) and os.path.exists(b):
                # Many frames repeat (static scenes): each distinct (recomp, Play!) pair is computed
                # once. Both PNG writers are deterministic, so equal file hashes mean equal pixels.
                k = (sha256_file(a), sha256_file(b), spec)
                rows[name]["pairs"][n] = k
                uniq.setdefault(k, (a, b, spec))
    t0 = time.time()
    with multiprocessing.Pool(min(jobs, 3)) as pool:
        vals = dict(zip(uniq.keys(), pool.map(pair_ssim, uniq.values())))
    print("compare: %d frame pairs, %d distinct, %.1fs with %d processes" %
          (sum(len(r["pairs"]) for r in rows.values()), len(uniq), time.time() - t0, min(jobs, 3)), flush=True)

    out_dir = os.path.join(RUNS, mode)
    os.makedirs(out_dir, exist_ok=True)
    gate = stride == 1
    hdr = ["name", "result", "offset", "frames_drawn", "compared", "below", "min", "mean", "worst_frame", "build", "run", "note"]
    lines = []
    for name in names:
        r = rows[name]
        st = read_kv(os.path.join(RUNS, mode, name, "recomp.tsv"))
        okey = r["kind"] != "play" or os.path.exists(os.path.join(RUNS, "oracle", name, "KEY"))
        per = {n: vals[k][0] for n, k in r["pairs"].items() if not isinstance(vals[k], str)}
        blank = all(vals[k][1] for k in r["pairs"].values() if not isinstance(vals[k], str))
        settled = settle_frames(os.path.join(RUNS, mode, name, "recomp"), SETTLE.get(name, 0), per)
        sizes = sorted({vals[k] for k in r["pairs"].values() if isinstance(vals[k], str)})
        with open(os.path.join(RUNS, mode, name, "ssim.tsv") if st else os.devnull, "w") as f:
            for n in sorted(per):
                f.write("%d\t%.6f%s\n" % (n, per[n], "\tsettle" if n in settled else ""))
        for n in settled:  # in ssim.tsv, not gated (DECISIONS #44)
            del per[n]
        below = sum(v < THRESHOLD for v in per.values())
        drawn = st.get("frames_drawn", "0")
        want = len(range(1, FRAMES + 1, stride))
        note = [r["offnote"]] if r["offnote"] else []
        if settled:
            note.append("settle: frames %s not gated (DECISIONS #44)" % ",".join(map(str, settled)))
        exit_frame = exited_at(name, mode, st) if r["kind"] == "play" else None
        if exit_frame:
            # The program returned from main at VBLANK E (vsync: 112 on both sides): frames after E
            # do not exist, so the gate compares up to E. Play! must have reached the same end of the
            # program (its stdout has as many lines as recomp's). DECISIONS #37.
            want = len(range(r["n0"], min(r["n0"] + FRAMES, exit_frame + 1), stride))
            note.append("program exited at frame %d (exit 0), compared %d..%d" % (exit_frame, r["n0"], exit_frame))
        want -= len(settled)
        if r["spec"] not in ("-", ""):
            note.append("region %s (%s)" % (r["spec"], r["ref"]))
        if r["kind"] != "play":
            note.append("reference %s, not Play!" % r["kind"])
        if r["spec"] == "skip":
            result = "SKIP"
        elif name in gold_new:
            write_golden(name, gold_new[name])
            result = "FAIL"
            note.append("no golden yet: wrote it from this run; review the frames and commit it")
        elif not st:
            result, note = "NOT_RUN", note + ["no recomp run"]
        elif st.get("build_rc") != "0":
            result = "BUILD_FAIL"
        elif not okey:
            result, note = "NO_ORACLE", note + ["Play! run failed or missing"]
        elif len(per) < want:
            result = "FAIL"
            if sizes:
                note.append("%d frames differ in size (%s)" % (len(r["pairs"]) - len(per), ", ".join(sizes)))
            if len(r["pairs"]) < want:
                note.append("recomp drew %s/%d frames (run %s)" % (drawn, RUN_FRAMES, st.get("run_rc")))
        else:
            result = "PASS" if min(per.values()) >= THRESHOLD else "FAIL"
        if per and blank:
            note.append("every compared Play! frame is one flat colour")
        if per:
            worst = min(per, key=lambda n: (per[n], n))
            mn, mean, wf = "%.6f" % per[worst], "%.6f" % (sum(per.values()) / len(per)), str(worst)
        else:
            mn = mean = wf = "-"
        lines.append([name, result, "%+d" % r["off"], drawn, str(len(per)), str(below), mn, mean, wf, st.get("build_rc", "-"),
                      st.get("run_rc", "-"), "; ".join(note)])
    with open(os.path.join(out_dir, "summary.tsv"), "w") as f:
        f.write("\t".join(hdr) + "\n")
        for l in lines:
            f.write("\t".join(str(v) for v in l) + "\n")
    npass = sum(l[1] == "PASS" for l in lines)
    md = ["# gsKit SSIM gate, mode %s%s" % (mode, "" if gate else " (stride %d: NOT a gate result)" % stride),
          "", "luma SSIM, recomp frame N vs Play! frame N+offset over %d frames from the first frame both have "
          "(offset = onset difference in [%d, %+d], else +1); pass = min >= %.2f." % (FRAMES, OFF_MIN, OFF_MAX, THRESHOLD),
          "", "| " + " | ".join(hdr) + " |", "|" + "---|" * len(hdr)]
    md += ["| " + " | ".join(str(v) for v in l) + " |" for l in lines]
    md += ["", "gskit-gate: %s %d/%d pass" % (mode, npass, len(lines))]
    open(os.path.join(out_dir, "summary.md"), "w").write("\n".join(md) + "\n")
    print("\n".join(md))
    return npass == len(lines)


def main(argv):
    args, opts = [], {"--jobs": 2, "--timeout": 600, "--stride": 1}
    i = 0
    while i < len(argv):
        if argv[i] in opts:
            opts[argv[i]] = int(argv[i + 1])
            i += 2
        else:
            args.append(argv[i])
            i += 1
    if not args or args[0] not in ("recomp", "oracle", "compare"):
        sys.exit(__doc__)
    step, rest = args[0], args[1:]
    if step in ("recomp", "compare"):
        if not rest or rest[0] not in ("interp", "translated"):
            sys.exit("gskit-gate: %s needs a mode: interp | translated" % step)
        mode, rest = rest[0], rest[1:]
    names = rest or ALL
    bad = [n for n in names if n not in ALL]
    if bad:
        sys.exit("gskit-gate: unknown example(s): %s (known: %s)" % (" ".join(bad), " ".join(ALL)))
    if step == "recomp":
        cmd_recomp(mode, names, opts["--jobs"], opts["--timeout"])
    elif step == "oracle":
        cmd_oracle(names, opts["--timeout"])
    else:
        sys.exit(0 if cmd_compare(mode, names, opts["--jobs"], opts["--stride"]) else 1)


if __name__ == "__main__":
    main(sys.argv[1:])
