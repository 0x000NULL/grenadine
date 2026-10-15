#!/usr/bin/env python3
"""M3 SSIM gate over the gsKit examples (STATUS.md M3.6, docs/gskit-status.md). Python 3 stdlib.

Driven by tools/gskit-gate.sh, which runs each step in the right container:

  gskit-gate.py recomp  <mode> [--jobs N] [--timeout S] NAME...   (build container)
      build each row's ELF with recomp (mode interp: --rounds 1 --no-translate; translated: the
      normal profile loop) and run it headless --frames 125 --deterministic with a fresh copy of
      the row's host dir, dumping frames 1..125 to runs/gskit-gate/<mode>/<name>/recomp; records
      the recomp binary's sha256 and the checkout's commit / dirty state in recomp.tsv
  gskit-gate.py oracle  NAME...                                   (oracle container)
      Play! frames 1..126 in one boot (tools/oracle/run.sh --all-frames) into
      runs/gskit-gate/oracle/<name>/, skipped when its KEY (ELF sha256, host dir hash, Play! patch
      set, run.sh and ssim.py sha256, oracle image id from $ORACLE_IMAGE, frame count) matches
  gskit-gate.py compare <mode> [--jobs N] [--stride K] [--update-golden] NAME...   (either container)
      luma (gated) and RGB SSIM of recomp frame N vs Play! frame N+offset over 120 frames, offset =
      Play!'s first non-flat frame minus recomp's when in [-3, +5], else +1 (docs/oracle.md "Frame
      alignment"), locked in tests/golden/gskit/offsets.tsv; stdout compared with Play!'s;
      per-row region/reference/options from tools/gskit-gate.tsv. Writes <name>/row.tsv and
      runs/gskit-gate/<mode>/summary.tsv + summary.md for NAME... A missing golden file is an error;
      --update-golden writes the golden hashes and locked offsets from this run instead.
      --stride > 1 is for quick looks only and marks the result as not a gate result.
  gskit-gate.py summary <mode>                                    (either container)
      summary.tsv + summary.md over every row from the row.tsv files of earlier compare runs (so
      compare can run in parts); exit 0 iff every row passes and all rows used one recomp build.

$GATE_RUNS (default runs/gskit-gate), $GATE_BUILD and $RECOMP pick the output, build and recomp.
"""
import hashlib
import multiprocessing
import os
import re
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
RUNS = os.environ.get("GATE_RUNS") or os.path.join(ROOT, "runs", "gskit-gate")
FRAMES = 120
THRESHOLD = 0.97
# Onset alignment (DECISIONS #36): the offset is Play!'s first non-flat frame minus recomp's,
# accepted in [OFF_MIN, OFF_MAX], else the bare-ELF rule +1 (docs/oracle.md "Frame alignment").
# Both sides run PAD frames past FRAMES so every offset in range still compares FRAMES frames.
OFF_MIN, OFF_MAX, DEFAULT_OFF = -3, 5, 1
PAD = 5
RUN_FRAMES = FRAMES + PAD
EXAMPLES = ["alpha", "atlas", "basic", "bigtex", "clut", "clutcsm", "coverflow", "cube", "fb", "fhdbg",
            "font", "fontm", "hires", "modetest", "modetesthires", "pixelperfect", "png-texture",
            "texstream", "textures", "vsync"]
UPDATE = False  # --update-golden


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def elf_of(name):
    """The example a row runs: its own name, or the tsv option elf= of an extra row (DECISIONS #47)."""
    return OPTS.get(name, {}).get("elf", name)


def host_dir(name):
    for n in (name, elf_of(name)):
        d = os.path.join(GSKIT, "host", n)
        if os.path.isdir(d):
            return d
    return None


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


def git_state():
    """The checkout the run used: HEAD and whether `git status --porcelain` lists anything."""
    def git(*a):
        try:
            return subprocess.run(["git", "-C", ROOT] + list(a), capture_output=True, text=True, timeout=120).stdout
        except (OSError, subprocess.SubprocessError):
            return ""
    # A submodule whose checkout differs only in line endings (host autocrlf) is not a source change;
    # a different submodule commit still counts.
    st = git("status", "--porcelain", "--ignore-submodules=dirty")
    return {"commit": git("rev-parse", "HEAD").strip() or "unknown",
            "dirty": "yes (%d paths)" % len(st.splitlines()) if st.strip() else "no"}


# ------------------------------------------------------------------ recomp side
def recomp_one(name, mode, recomp, build_root, timeout, meta):
    res = os.path.join(RUNS, mode, name)
    dump = os.path.join(res, "recomp")
    shutil.rmtree(res, ignore_errors=True)
    os.makedirs(dump)
    elf = elf_of(name)
    cmd = [recomp, "build", os.path.join(GSKIT, elf + ".elf"), "--platform", "ps2", "--target", "x86_64-linux",
           "--out", build_root, "--no-package"]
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
    st.update(meta)
    t0 = time.time()
    with open(os.path.join(res, "build.log"), "w") as log:
        try:
            st["build_rc"] = subprocess.call(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
        except subprocess.TimeoutExpired:
            st["build_rc"] = "timeout"
    shutil.rmtree(build_hd, ignore_errors=True)
    st["build_s"] = "%.1f" % (time.time() - t0)
    binary = os.path.join(build_root, elf, "x86_64-linux", elf)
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
    print("%-17s build=%s run=%s frames=%d (%ss)" % (name, st["build_rc"], st["run_rc"],
                                                     st["frames_drawn"], st.get("run_s", "-")), flush=True)


def cmd_recomp(mode, names, jobs, timeout):
    recomp = os.environ.get("RECOMP", "/work/build/linux-release/recomp")
    build_root = os.environ.get("GATE_BUILD", "/work/build/gskit-gate/" + mode)
    if not os.path.exists(recomp):
        sys.exit("gskit-gate: no recomp at %s (set RECOMP)" % recomp)
    meta = dict(git_state(), recomp_sha256=sha256_file(recomp))
    # Rows of one ELF share its build dir (--out <root>/<elf>), so they run one after another.
    groups = {}
    for n in names:
        groups.setdefault(elf_of(n), []).append(n)

    def run_group(g):
        for n in g:
            recomp_one(n, mode, recomp, build_root, timeout, meta)
    with ThreadPoolExecutor(jobs) as ex:
        list(ex.map(run_group, groups.values()))


# ------------------------------------------------------------------ oracle side
def oracle_key(name):
    pset = hashlib.sha256()
    for p in ["docker/oracle.Dockerfile"] + sorted(
            "docker/oracle/" + f for f in os.listdir(os.path.join(ROOT, "docker", "oracle"))):
        pset.update(open(os.path.join(ROOT, p), "rb").read())
    return {"elf_sha256": sha256_file(os.path.join(GSKIT, elf_of(name) + ".elf")),
            "host_dir_sha256": tree_hash(host_dir(name)),
            "play_patchset_sha256": pset.hexdigest(),
            "run_sh_sha256": sha256_file(os.path.join(ROOT, "tools", "oracle", "run.sh")),
            "ssim_py_sha256": sha256_file(os.path.join(ROOT, "tools", "oracle", "ssim.py")),
            "oracle_image": os.environ.get("ORACLE_IMAGE", ""),
            "frames": str(RUN_FRAMES + 1)}


def cmd_oracle(names, timeout):
    if not os.environ.get("ORACLE_IMAGE"):
        sys.exit("gskit-gate: oracle needs ORACLE_IMAGE=<docker image id of recomp-oracle> (part of the cache key; "
                 "tools/gskit-gate.sh passes it)")
    for name in names:
        if TABLE.get(name, ("", "", "play"))[2] != "play":
            print("%-17s oracle skipped (reference %s)" % (name, TABLE[name][2]), flush=True)
            continue
        out = os.path.join(RUNS, "oracle", name)
        key = oracle_key(name)
        if read_kv(os.path.join(out, "KEY")) == key and os.path.exists(frame_path(out, RUN_FRAMES + 1)):
            print("%-17s oracle cached" % name, flush=True)
            continue
        shutil.rmtree(out, ignore_errors=True)
        hd = fresh_host_copy(name)
        t0 = time.time()
        rc = subprocess.call(["sh", os.path.join(ROOT, "tools", "oracle", "run.sh"),
                              os.path.join(GSKIT, elf_of(name) + ".elf"), "--frames", str(RUN_FRAMES + 1),
                              "--all-frames", "--host-dir", hd, "--timeout", str(timeout), "--out", out])
        shutil.rmtree(hd, ignore_errors=True)
        if rc == 0:
            write_kv(os.path.join(out, "KEY"), key)  # only a complete run becomes a cache entry
        print("%-17s oracle run.sh exit %d (%.1fs)" % (name, rc, time.time() - t0), flush=True)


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
        f += [""] * (7 - len(f))
        table[f[0]] = (f[1], f[2], f[3] or "play", int(f[4] or 1))
        if f[5]:
            SETTLE[f[0]] = int(f[5])
        OPTS[f[0]] = dict(kv.split("=", 1) for kv in f[6].split(",") if kv)
        bad = set(OPTS[f[0]]) - {"elf", "period", "exit", "stdout", "gate"}
        if bad or OPTS[f[0]].get("stdout", "exact") not in ("exact", "digits", "skip"):
            sys.exit("%s: unknown option in %r" % (p, line))
        if f[0] not in EXAMPLES and OPTS[f[0]].get("elf") not in EXAMPLES:
            sys.exit("%s: extra row %s needs elf=<example>" % (p, f[0]))
    return table


SETTLE = {}  # name -> K: the first K recomp frames of each video mode are not gated (DECISIONS #44)
OPTS = {}    # name -> {elf, period, exit, stdout} (tsv column options, DECISIONS #47-#50)
TABLE = load_table()
ALL = EXAMPLES + [n for n in TABLE if n not in EXAMPLES]  # the 20 examples, then the extra rows


def run_frames(name):
    """Frames the recomp run goes to: the compared window (FRAMES from `first`) plus PAD."""
    return TABLE.get(name, ("-", "", "play", 1))[3] - 1 + RUN_FRAMES


def dump_list(name):
    """--dump-frames for a row that is not compared with Play!: only its window."""
    first = TABLE[name][3]
    return ",".join(str(n) for n in range(first, first + FRAMES))


def _mask_vsync(w, h):
    """vsync.c moves its 150x150 sprite 10 px per scene around a ring: right while x + 150 < W - 10,
    down while y + 150 < H - 10, then left to x = 10 and up to y = 10. So x takes 10..480 and y
    10..ymax, ymax = the first 10 + 10k with y + 150 >= H - 10 (PAL 512: 360; NTSC 448: 290). The
    compared area is everything no sprite position covers: the 10-px borders on top, left and right,
    and the inside of the ring (160..480 x 160..ymax). The bottom border is left out: after the
    switch to NTSC a sprite carried over from the PAL path (y up to 360) still covers rows up to 448.
    DECISIONS #48."""
    ymax = 10
    while ymax + 150 < h - 10:
        ymax += 10
    return [(0, 0, w, 10), (0, 10, 10, h - 10), (w - 10, 10, 10, h - 10), (160, 160, w - 320, ymax - 160)]


MASKS = {"vsync": _mask_vsync}


def regions(img, spec):
    """The rectangles of a region spec cut from img: '-' the whole image, 'x,y,w,h', or 'mask:<name>'."""
    if spec in ("", "-"):
        return [img]
    w0, h0, rows = img
    rects = MASKS[spec[5:]](w0, h0) if spec.startswith("mask:") else [tuple(int(v) for v in spec.split(","))]
    return [(w, h, [r[x * 3:(x + w) * 3] for r in rows[y:y + h]]) for x, y, w, h in rects]


def dims(rs):
    return " + ".join("%dx%d" % r[:2] for r in rs)


def ssim_rects(ra, rb, channels):
    """SSIM over several rectangles: the mean over all their 8x8 windows (window-count weighted)."""
    tot = n = 0
    for a, b in zip(ra, rb):
        k = (a[0] - S.WIN + 1) * (a[1] - S.WIN + 1)
        tot += k * (1.0 if a == b else S.ssim(a, b, channels))  # identical pixels: exactly 1.0
        n += k
    return tot / n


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


def check_sequence(seq, period, ncand):
    """seq = [(frame, best candidate)] of an analytic reference with several pictures shown in turn
    (fhdbg). The best candidate must step 0 -> 1 -> .. -> ncand-1 -> 0, each picture `period` frames
    (+-1) between two switches, and the window must contain the switches 120 frames imply. Returns
    (errors, band): band = the frame before and the first frame of every switch, compared but not
    gated (a switch can tear: DECISIONS #49)."""
    errs, switches = [], []
    for (n, c), (_, pc) in zip(seq[1:], seq):
        if c != pc:
            switches.append(n)
            if c != (pc + 1) % ncand:
                errs.append("frame %d shows picture %d after %d" % (n, c + 1, pc + 1))
    for s0, s1 in zip(switches, switches[1:]):
        if abs(s1 - s0 - period) > 1:
            errs.append("picture shown %d frames (%d..%d), not %d+-1" % (s1 - s0, s0, s1 - 1, period))
    if seq and len(switches) < (seq[-1][0] - seq[0][0] + 1) // period - 1:
        errs.append("%d picture switches in %d frames (period %d)" % (len(switches), len(seq), period))
    return errs, sorted({m for s in switches for m in (s - 1, s)})


def stdout_matches(name, mode, rule):
    """recomp's stdout vs Play!'s under the row's rule: exact, digits (every digit run counts as equal:
    vsync prints scene counts that depend on GS speed, DECISIONS #34) or skip. None = not compared."""
    if rule == "skip":
        return None
    try:
        out = open(os.path.join(RUNS, mode, name, "stdout.txt"), errors="replace").read()
        ref = open(os.path.join(RUNS, "oracle", name, "stdout.txt"), errors="replace").read()
    except OSError:
        return False
    if rule == "digits":
        out, ref = re.sub(r"\d+", "#", out), re.sub(r"\d+", "#", ref)
    return out == ref


# ------------------------------------------------------------------ non-Play! references (DECISIONS #41)
GOLDEN = os.path.join(ROOT, "tests", "golden", "gskit")
OFFSETS = os.path.join(GOLDEN, "offsets.tsv")
REF_IMAGES = {}  # "analytic:<name>" -> [(w, h, rows)], filled before the SSIM pool forks


def read_golden(name):
    """tests/golden/gskit/<name>.sha256 as {frame: hash}. Missing: an error, unless --update-golden."""
    p = os.path.join(GOLDEN, name + ".sha256")
    try:
        with open(p) as f:
            return {int(a): b for a, b in (l.split() for l in f if l.strip())}
    except OSError as e:
        if UPDATE:
            return None
        sys.exit("gskit-gate: %s: %s (a golden is written only by `compare --update-golden`, after reviewing the frames)" % (p, e.strerror))


def write_golden(name, hashes):
    os.makedirs(GOLDEN, exist_ok=True)
    with open(os.path.join(GOLDEN, name + ".sha256"), "w") as f:
        for n in sorted(hashes):
            f.write("%d %s\n" % (n, hashes[n]))


def golden_hash(path, spec):
    """The sha256 of the frame PNG (whole frame, both PNG writers are deterministic), or of the raw
    RGB bytes of the region's rectangles (a lock on part of the frame, DECISIONS #47)."""
    if spec in ("", "-"):
        return sha256_file(path)
    h = hashlib.sha256()
    for w, hh, rows in regions(S.read_png(path), spec):
        h.update(b"%dx%d\n" % (w, hh))
        for r in rows:
            h.update(bytes(r))
    return h.hexdigest()


def read_offsets():
    return {k: int(v) for k, v in read_kv(OFFSETS).items()}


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
    """display_frame's bilinear resample of an RGB picture (rows of w*3 bytes), in floats.
    A port of recomp's own display.cpp code, so it is shared with what it checks (DECISIONS #42)."""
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
    per channel with the DIMX matrix gsKit sets: 4,2,5,3, 0,6,1,7, 5,3,4,2, 1,7,0,6 (3-bit signed)
    with entry 15 = 0, because gsKit_init_global copies only 15 entries into the calloc'd GSGLOBAL
    (gsKit 8ef73d0 ee/gs/src/gsInit.c:530 `for(i = 0; i < 15; i++)`); GS_SETREG_DIMX (gsInit.h:808)
    also writes 0 for entry 14, whose value is 0 anyway. DECISIONS #42."""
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
    """One distinct frame pair -> {luma, rgb, blank, cand}, or a string when the sizes differ."""
    a, b, spec = args
    if b[0] == "golden":  # recorded frame hash: identical or not
        return {"luma": 1.0 if golden_hash(a, spec) == b[1] else 0.0}
    ia = regions(S.read_png(a), spec)
    if b[0] == "ref":  # analytic picture(s): the best match of the candidates, which one is recorded
        cands = [regions(c, spec) for c in REF_IMAGES[b[1]]]
        if dims(ia) != dims(cands[0]):
            return "%s vs %s" % (dims(ia), dims(cands[0]))
        lumas = [ssim_rects(ia, c, "luma") for c in cands]
        i = max(range(len(lumas)), key=lambda k: lumas[k])
        return {"luma": lumas[i], "rgb": ssim_rects(ia, cands[i], "rgb"), "cand": i}
    pb = S.read_png(b)
    ib = regions(pb, spec)
    if dims(ia) != dims(ib):
        return "%s vs %s" % (dims(ia), dims(ib))  # e.g. a mode switch only one side made
    px = bytes(pb[2][0][:3])
    blank = all(r == px * pb[0] for r in pb[2])  # Play! frame is one flat colour
    return {"luma": ssim_rects(ia, ib, "luma"), "rgb": ssim_rects(ia, ib, "rgb"), "blank": blank}


def cache_tag():
    """Play!-pair SSIM values are cached by (recomp file hash, Play! file hash, region), valid while
    ssim.py and the code that turns a pair into values (regions, masks, pair_ssim) are unchanged
    (identical frames in both modes are computed once)."""
    import inspect
    h = hashlib.sha256(open(os.path.join(ROOT, "tools", "oracle", "ssim.py"), "rb").read())
    for f in (regions, ssim_rects, pair_ssim) + tuple(MASKS.values()):
        h.update(inspect.getsource(f).encode())
    return h.hexdigest()[:16]


def load_cache(tag):
    out = {}
    try:
        for l in open(os.path.join(RUNS, "ssim-cache.tsv")):
            f = l.rstrip("\n").split("\t")
            if len(f) == 6 and f[0] == tag:
                out[(f[1], f[2])] = {"luma": float(f[3]), "rgb": float(f[4]), "blank": f[5] == "1"}
    except OSError:
        pass
    return out


def cmd_compare(mode, names, jobs, stride):
    table = TABLE
    rows, uniq = {}, {}
    prepare_references({r[2] for n in names for r in [table.get(n, ("", "", "play", 1))]})
    tag = cache_tag()
    cache = load_cache(tag)
    offsets = read_offsets()
    gold_written = {}
    for name in names:
        rdir = os.path.join(RUNS, mode, name, "recomp")
        odir = os.path.join(RUNS, "oracle", name)
        spec, ref, kind, first = table.get(name, ("-", "", "play", 1))
        rows[name] = {"spec": spec, "ref": ref, "pairs": {}, "off": DEFAULT_OFF, "offnote": "", "n0": first, "kind": kind}
        if kind != "play":  # DECISIONS #33(b): a reference that is not Play!'s, frames compared as they are
            rows[name]["off"] = 0
            gold = read_golden(name) if kind == "golden" else {}
            if gold is None:  # --update-golden and no golden yet: write it from this run
                gold = {n: golden_hash(frame_path(rdir, n), spec) for n in range(first, first + FRAMES)
                        if os.path.exists(frame_path(rdir, n))}
                write_golden(name, gold)
                gold_written[name] = True
            for n in range(first, first + FRAMES, stride):
                a = frame_path(rdir, n)
                if not os.path.exists(a):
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
    vals = {k: cache[(k[0] + " " + k[1], k[2])] for k in uniq if isinstance(k[1], str) and (k[0] + " " + k[1], k[2]) in cache}
    todo = [k for k in uniq if k not in vals]
    t0 = time.time()
    with multiprocessing.Pool(min(jobs, 3)) as pool:
        vals.update(zip(todo, pool.map(pair_ssim, [uniq[k] for k in todo])))
    with open(os.path.join(RUNS, "ssim-cache.tsv"), "a") as f:
        for k in todo:
            v = vals[k]
            if isinstance(k[1], str) and not isinstance(v, str):
                f.write("%s\t%s %s\t%s\t%.17g\t%.17g\t%d\n" % (tag, k[0], k[1], k[2], v["luma"], v["rgb"], v["blank"]))
    print("compare: %d frame pairs, %d distinct, %d computed (%d cached), %.1fs with %d processes" %
          (sum(len(r["pairs"]) for r in rows.values()), len(uniq), len(todo), len(uniq) - len(todo),
           time.time() - t0, min(jobs, 3)), flush=True)

    gate = stride == 1
    lines = []
    for name in names:
        r = rows[name]
        opts = OPTS.get(name, {})
        st = read_kv(os.path.join(RUNS, mode, name, "recomp.tsv"))
        okey = r["kind"] != "play" or os.path.exists(os.path.join(RUNS, "oracle", name, "KEY"))
        good = {n: vals[k] for n, k in r["pairs"].items() if not isinstance(vals[k], str)}
        per = {n: v["luma"] for n, v in good.items()}
        rgb = {n: v["rgb"] for n, v in good.items() if "rgb" in v}
        blank = all(v.get("blank") for v in good.values())
        settled = settle_frames(os.path.join(RUNS, mode, name, "recomp"), SETTLE.get(name, 0), per)
        seq_errs, band = [], []
        if opts.get("period"):
            seq_errs, band = check_sequence([(n, good[n]["cand"]) for n in sorted(good)], int(opts["period"]),
                                            len(REF_IMAGES[r["kind"]]))
            band = [n for n in band if n in per and n not in settled]
        sizes = sorted({vals[k] for k in r["pairs"].values() if isinstance(vals[k], str)})
        with open(os.path.join(RUNS, mode, name, "ssim.tsv") if st else os.devnull, "w") as f:
            for n in sorted(per):
                f.write("%d\t%.6f\t%s%s%s\n" % (n, per[n], "%.6f" % rgb[n] if n in rgb else "-",
                                                "\tpicture %d" % (good[n]["cand"] + 1) if "cand" in good[n] else "",
                                                "\tsettle" if n in settled else "\tswitch" if n in band else ""))
        for n in settled + band:  # in ssim.tsv, not gated (DECISIONS #44, #49)
            del per[n]
            rgb.pop(n, None)
        below = sum(v < THRESHOLD for v in per.values())
        drawn = st.get("frames_drawn", "0")
        want = len(range(1, FRAMES + 1, stride))
        note = [r["offnote"]] if r["offnote"] else []
        if settled:
            note.append("settle: frames %s not gated (DECISIONS #44)" % ",".join(map(str, settled)))
        if band:
            note.append("picture switch: frames %s not gated (DECISIONS #49)" % ",".join(map(str, band)))
        out_ok = None
        if r["kind"] == "play":
            out_ok = stdout_matches(name, mode, opts.get("stdout", "exact"))
            note.append({None: "stdout not compared (%s)" % r["ref"], True: "stdout == Play!" +
                         (" (digits masked)" if opts.get("stdout") == "digits" else ""),
                         False: "stdout differs from Play!'s"}[out_ok])
        exit_frame = None
        errp = os.path.join(RUNS, mode, name, "stderr.txt")
        err = open(errp, errors="replace").read() if os.path.exists(errp) else ""
        if opts.get("exit") == "early" and st.get("run_rc") == "0" and 0 < int(drawn) < RUN_FRAMES and \
                "--frames %d reached" % RUN_FRAMES not in err and out_ok:
            # Opt-in per row (DECISIONS #37, #50): the program returned from main at VBLANK E with exit 0
            # (vsync: 112), and Play! printed the same stdout up to the program's end, so the gate
            # compares up to E: frames after E do not exist on recomp.
            exit_frame = int(drawn)
            want = len(range(r["n0"], min(r["n0"] + FRAMES, exit_frame + 1), stride))
            note.append("program exited at frame %d (exit 0), compared %d..%d" % (exit_frame, r["n0"], exit_frame))
        want -= len(settled) + len(band)
        if r["spec"] not in ("-", ""):
            note.append("region %s (%s)" % (r["spec"], r["ref"]))
        if r["kind"] != "play":
            note.append("reference %s, not Play!" % r["kind"])
        locked = offsets.get(name)
        if r["kind"] == "play" and UPDATE:
            offsets[name] = r["off"]
        if r["spec"] == "skip":
            result = "SKIP"
        elif not st:
            result, note = "NOT_RUN", note + ["no recomp run"]
        elif st.get("build_rc") != "0":
            result = "BUILD_FAIL"
        elif not okey:
            result, note = "NO_ORACLE", note + ["Play! run failed or missing"]
        elif len(per) < want:
            result = "FAIL"
            if sizes:
                note.append("%d frames differ in size (%s)" % (len(r["pairs"]) - len(good), ", ".join(sizes)))
            if len(r["pairs"]) < want:
                note.append("recomp drew %s/%d frames (run %s)" % (drawn, run_frames(name), st.get("run_rc")))
        else:
            result = "PASS" if min(per.values()) >= THRESHOLD else "FAIL"
        if seq_errs:
            result = "FAIL"
            note.append("picture order: " + "; ".join(seq_errs))
        if out_ok is False:
            result = "FAIL"
        if r["kind"] == "play" and not UPDATE and locked != r["off"]:
            result = "FAIL"
            note.append("offset %+d, locked %s in tests/golden/gskit/offsets.tsv (S8)" %
                        (r["off"], "none" if locked is None else "%+d" % locked))
        if name in gold_written:
            note.append("golden written by --update-golden: review the frames before committing it")
        if per and blank:
            note.append("every compared Play! frame is one flat colour")
        if per:
            worst = min(per, key=lambda n: (per[n], n))
            mn, mean, wf = "%.6f" % per[worst], "%.6f" % (sum(per.values()) / len(per)), str(worst)
        else:
            mn = mean = wf = "-"
        mr = ("%.6f" % min(rgb.values())) if rgb else "-"
        line = [name, result, "%+d" % r["off"], drawn, str(len(per)), str(below), mn, mean, wf, mr,
                st.get("build_rc", "-"), st.get("run_rc", "-"), "; ".join(note)]
        lines.append(line)
        if st:
            write_kv(os.path.join(RUNS, mode, name, "row.tsv"),
                     dict(zip(HDR, line), stride=str(stride), commit=st.get("commit", "?"), dirty=st.get("dirty", "?"),
                          recomp_sha256=st.get("recomp_sha256", "?")))
    if UPDATE:
        with open(OFFSETS, "w") as f:
            f.write("".join("%s\t%+d\n" % (k, offsets[k]) for k in ALL if k in offsets))
    return write_summary(mode, lines, [read_kv(os.path.join(RUNS, mode, n, "row.tsv")) for n in names], gate, stride)


HDR = ["name", "result", "offset", "frames_drawn", "compared", "below", "min", "mean", "worst_frame", "min_rgb",
       "build", "run", "note"]


def write_summary(mode, lines, metas, gate, stride):
    builds = sorted({(m.get("commit", "?"), m.get("dirty", "?"), m.get("recomp_sha256", "?")) for m in metas if m})
    out_dir = os.path.join(RUNS, mode)
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "summary.tsv"), "w") as f:
        for i, b in enumerate(builds):
            f.write("# build%s\tcommit %s\tdirty %s\trecomp_sha256 %s\n" % ("" if len(builds) == 1 else " %d" % i, *b))
        f.write("\t".join(HDR) + "\n")
        for l in lines:
            f.write("\t".join(str(v) for v in l) + "\n")
    # gate=no rows (DECISIONS #47) are measured and shown, not counted in the verdict.
    diag = [l for l in lines if OPTS.get(l[0], {}).get("gate") == "no"]
    gated = [l for l in lines if l not in diag]
    npass = sum(l[1] == "PASS" for l in gated)
    rgb_ok = all(l[9] != "-" and float(l[9]) >= THRESHOLD for l in lines if l[1] == "PASS" and l[9] != "-")
    md = ["# gsKit SSIM gate, mode %s%s" % (mode, "" if gate else " (stride %d: NOT a gate result)" % stride), ""]
    md += ["- recomp build: commit `%s`, dirty: %s, recomp sha256 `%s`" % b for b in builds]
    if len(builds) > 1:
        md.append("- **rows come from %d different recomp builds: not one gate result**" % len(builds))
    md += ["", "luma SSIM (gated), recomp frame N vs Play! frame N+offset over %d frames from the first frame both have "
           "(offset = onset difference in [%d, %+d], else +1, locked in tests/golden/gskit/offsets.tsv); pass = min >= %.2f. "
           "min_rgb = the mean of R, G and B SSIM, reported, not gated%s." %
           (FRAMES, OFF_MIN, OFF_MAX, THRESHOLD, " (every passing row with an RGB value is >= %.2f there too)" % THRESHOLD
            if rgb_ok else ""),
           "", "| " + " | ".join(HDR) + " |", "|" + "---|" * len(HDR)]
    md += ["| " + " | ".join(str(v) for v in l) + " |" for l in lines]
    md += ["", "gskit-gate: %s %d/%d pass" % (mode, npass, len(gated))]
    if diag:
        md.append("diagnostic rows (gate=no, not counted): " + ", ".join("%s %s" % (l[0], l[1]) for l in diag))
    open(os.path.join(out_dir, "summary.md"), "w").write("\n".join(md) + "\n")
    print("\n".join(md))
    return npass == len(gated) and len(builds) == 1 and gate


def cmd_summary(mode):
    metas = [read_kv(os.path.join(RUNS, mode, n, "row.tsv")) for n in ALL]
    lines = [[m.get(h, "-") for h in HDR] if m else [n, "NOT_RUN"] + ["-"] * 10 + ["no compare run"]
             for n, m in zip(ALL, metas)]
    return write_summary(mode, lines, metas, all(m.get("stride", "1") == "1" for m in metas), 1)


def main(argv):
    global UPDATE
    args, opts = [], {"--jobs": 2, "--timeout": 600, "--stride": 1}
    i = 0
    while i < len(argv):
        if argv[i] in opts:
            opts[argv[i]] = int(argv[i + 1])
            i += 2
        elif argv[i] == "--update-golden":
            UPDATE = True
            i += 1
        else:
            args.append(argv[i])
            i += 1
    if not args or args[0] not in ("recomp", "oracle", "compare", "summary"):
        sys.exit(__doc__)
    step, rest = args[0], args[1:]
    if step in ("recomp", "compare", "summary"):
        if not rest or rest[0] not in ("interp", "translated"):
            sys.exit("gskit-gate: %s needs a mode: interp | translated" % step)
        mode, rest = rest[0], rest[1:]
    if step == "summary":
        sys.exit(0 if cmd_summary(mode) else 1)
    names = rest or ALL
    bad = [n for n in names if n not in ALL]
    if bad:
        sys.exit("gskit-gate: unknown row(s): %s (known: %s)" % (" ".join(bad), " ".join(ALL)))
    if step == "recomp":
        cmd_recomp(mode, names, opts["--jobs"], opts["--timeout"])
    elif step == "oracle":
        cmd_oracle(names, opts["--timeout"])
    else:
        sys.exit(0 if cmd_compare(mode, names, opts["--jobs"], opts["--stride"]) else 1)


if __name__ == "__main__":
    main(sys.argv[1:])
