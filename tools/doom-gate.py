#!/usr/bin/env python3
"""M4.5 Doom gate (docs/doom-gate.md, DECISIONS #62). Python 3 stdlib. Driven by tools/doom-gate.sh,
which runs each step in its container under the heavy-work slots:

  doom-gate.py build [--windows]          (build container, build slot)
      recomp build of doomdemo.elf and doom.elf for x86_64-linux, interp (--rounds 1 --no-translate
      --profile-frames 1) and translated (the normal profile loop), into $GATE_BUILD/<mode>; with
      --windows also the x86_64-windows translated binaries from the same --out (the converged
      inventory). Records the recomp binary's sha256 and the checkout's HEAD / dirty state
      (DECISIONS #51 B1) in runs/doom-gate/recomp.tsv.
  doom-gate.py run                        (build container, title slot)
      doomdemo: --headless --frames 6000 --deterministic --hash-out --trace (the demo ends at
      field 5417 with exit 0); doom.elf: --frames 600 --pad-script tests/elf/doom/doom-menu.pad,
      dumps of fields 300 (title), 400 (main menu open), 600. Each run on a fresh copy of
      cache/doom/host/. Results in runs/doom-gate/<elf>-<mode>/.
  doom-gate.py oracle                     (oracle container, title slot)
      Play! (tools/oracle/run.sh, docs/oracle.md) runs doomdemo.elf on a fresh copy of the WAD for
      ORACLE_FIELDS fields; its DG lines go to runs/doom-gate/oracle/dg.txt. Cached by KEY (ELF,
      WAD, run.sh, patch set and image id).
  doom-gate.py compare [--no-strict-state] [--no-oracle] [--skip-build]   (build container)
      applies the checksum policy below; writes runs/doom-gate/summary.md and prints DOOM_GATE_OK or
      DOOM_GATE_FAIL. By default (DECISIONS #61) it also requires doom.elf's interp and translated final state
      hashes to be equal (the real-clock build; off until the timer drift fix lands, M4.5a).
  doom-gate.py pixels <recomp dump dir> <native raw dir> <frame,...>   (build container)
      pixel-level evidence for listed frames: recomp's displayed 640x448 frame dumps are turned
      back into the 320x200 buffer (nearest-scaled texture, exact: the CRC of the result must equal
      recomp's DGFRAME crc), then compared with native's raw dump (tools/doom-native.sh dump):
      differing pixels, their bounding box, luma and RGB SSIM. Prints a table.
  doom-gate.py winpkg                     (build container)
      out/doom-win/: doomdemo.exe, doom.exe, freedoom2.wad + Freedoom COPYING/CREDITS, the Linux
      results (DG lines, hash.json, doom stdout), the pad script and check.ps1; plus the zip
      out/doom-win.zip.

Checksum policy (DECISIONS #62). References: tests/elf/doom/doomdemo.expected (native Linux build,
ASLR off), tests/elf/doom/doomdemo.ps2.expected (Play!'s DG lines of the same ELF: an independent
PS2 implementation, same 32-bit memory layout), tests/elf/doom/doomdemo.frames.tsv (every frame
whose CRC is not the native one, with its class and evidence).
  P1  every recomp run (interp, translated) prints exactly the DG lines of doomdemo.ps2.expected:
      the frame sequence, every gametic, every CRC (all 2702 frames, no tolerance) and DGEND.
  P2  against native: DGEND and every frame's gametic exact; every CRC exact except the frames of
      doomdemo.frames.tsv. Class native-unstable (the CRC differs between native runs, i.e. reads
      of heap addresses: doomdemo.addrdep): no native CRC comparison, state (gametic) only. Class
      ps2-layout (stable on native, the PS2 picture differs by a few pixels): the native CRC is the
      recorded one and the PS2 CRC the recorded one (P1); pixel count and SSIM vs native are
      recorded evidence, not a tolerance.
  P3  the committed files agree: doomdemo.ps2.expected differs from doomdemo.expected exactly in
      the CRCs of the frames.tsv rows whose CRCs differ, with the recorded values; every addrdep
      frame is a native-unstable row.
  P4  Play! (when the oracle step ran): its DG lines == doomdemo.ps2.expected. Under --no-oracle
      an INFO row (nothing compared), as is P0 under --no-native; the summary's options line says
      which steps ran, and an M4 gate result needs every one (tools/m4-gate.py, DECISIONS #68).
  P5  interp and translated doomdemo: identical stdout and final state hash; translated coverage
      (cycles in translated code / all cycles) >= 99%.
  P6  doom.elf smoke: both modes exit 0 at --frames, identical stdout, no unknown-syscall /
      unhandled-MMIO / unknown-RPC lines, identical frame dumps, and field 400's picture equals the
      golden main-menu picture (tests/golden/doom/doom-smoke.tsv, decoded-pixel sha256).
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zlib

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools", "oracle"))
import ssim as S  # noqa: E402

DOOM = os.path.join(ROOT, "tests", "elf", "doom")
ELFDIR = os.path.join(ROOT, "tests", "elf", "bin", "doom")
WADDIR = os.path.join(ROOT, "cache", "doom", "host")
WAD_SHA256 = "a8772e088847032510d97ba2312406a6998f21cbab44d4ff10696faa9c0ecd4b"
RUNS = os.environ.get("GATE_RUNS") or os.path.join(ROOT, "runs", "doom-gate")
EXPECTED = os.path.join(DOOM, "doomdemo.expected")
PS2_EXPECTED = os.path.join(DOOM, "doomdemo.ps2.expected")
FRAMES_TSV = os.path.join(DOOM, "doomdemo.frames.tsv")
ADDRDEP = os.path.join(DOOM, "doomdemo.addrdep")
PAD = os.path.join(DOOM, "doom-menu.pad")
GOLDEN = os.path.join(ROOT, "tests", "golden", "doom", "doom-smoke.tsv")
DEMO_FIELDS = 6000          # the demo ends at field 5417 (exit 0)
DOOM_FIELDS = 600
DOOM_DUMPS = (300, 400, 600)  # title, main menu open (Start at 300), menu over the attract demo
MENU_FIELD = 400
PROFILE = {"doomdemo": 300, "doom": 600}
ORACLE_FIELDS = 8000        # Play! needs ~6400 fields for the 2702 frames (docs/doom-gate.md)
COVERAGE_MIN = 0.99
BAD_LINE = re.compile(r"unknown syscall|unhandled|not implemented|unknown rpc|unknown server", re.I)
ELFS = ("doomdemo", "doom")
MODES = ("interp", "translated")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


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
    def git(*a):
        try:
            return subprocess.run(["git", "-C", ROOT] + list(a), capture_output=True, text=True, timeout=120).stdout
        except (OSError, subprocess.SubprocessError):
            return ""
    st = git("status", "--porcelain", "--ignore-submodules=dirty")
    return {"commit": git("rev-parse", "HEAD").strip() or "unknown",
            "dirty": "yes (%d paths)" % len(st.splitlines()) if st.strip() else "no"}


def recomp_path():
    bd = os.environ.get("BUILD_DIR", "build")
    return os.environ.get("RECOMP") or "/work/%s/linux-release/recomp" % bd


def gate_build():
    bd = os.environ.get("BUILD_DIR", "build")
    return os.environ.get("GATE_BUILD") or "/work/%s/doom-gate" % bd


def fresh_host():
    wad = os.path.join(WADDIR, "freedoom2.wad")
    if not os.path.exists(wad):
        sys.exit("doom-gate: %s missing; run tools/doom-fetch.sh" % wad)
    d = tempfile.mkdtemp(prefix="doom-host-")
    shutil.copy(wad, d)
    return d


def binary(mode, elf, triple="x86_64-linux"):
    return os.path.join(gate_build(), mode, elf, triple, elf + (".exe" if "windows" in triple else ""))


def dg_lines(path):
    with open(path, errors="replace") as f:
        return [l.rstrip("\r\n") for l in f if l.startswith("DG")]


def parse_dg(lines):
    """-> ({frame: (gametic, crc)}, [frame order], DGEND line or None, other DG lines)"""
    frames, order, end, other = {}, [], None, []
    for l in lines:
        p = l.split()
        if p[0] == "DGFRAME" and len(p) == 6 and p[2] == "gametic" and p[4] == "crc":
            n = int(p[1])
            frames[n] = (int(p[3]), p[5])
            order.append(n)
        elif p[0] == "DGEND":
            end = l
        else:
            other.append(l)
    return frames, order, end, other


def load_policy():
    rows = {}
    with open(FRAMES_TSV) as f:
        for l in f:
            if l.startswith("#") or not l.strip():
                continue
            c = l.rstrip("\n").split("\t")
            rows[int(c[0])] = {"class": c[1], "native_crc": c[2], "ps2_crc": c[3], "pixels": c[4],
                               "ssim_luma": c[5], "ssim_rgb": c[6], "note": c[7] if len(c) > 7 else ""}
    return rows


# ------------------------------------------------------------------ build
def cmd_build(windows):
    recomp = recomp_path()
    if not os.path.exists(recomp):
        sys.exit("doom-gate: no recomp at %s (make check BUILD_DIR=..., or set RECOMP)" % recomp)
    os.makedirs(RUNS, exist_ok=True)
    meta = dict(git_state(), recomp=recomp, recomp_sha256=sha256_file(recomp))
    for elf in ELFS:
        meta["%s_elf_sha256" % elf] = sha256_file(os.path.join(ELFDIR, elf + ".elf"))
    meta["wad_sha256"] = sha256_file(os.path.join(WADDIR, "freedoom2.wad"))
    jobs = os.environ.get("RECOMP_JOBS", "8")
    ok = True
    targets = [("x86_64-linux", m) for m in MODES] + ([("x86_64-windows", "translated")] if windows else [])
    for elf in ELFS:
        for triple, mode in targets:
            res = os.path.join(RUNS, "build", "%s-%s-%s" % (elf, mode, triple))
            os.makedirs(res, exist_ok=True)
            hd = fresh_host()
            cmd = [recomp, "build", os.path.join(ELFDIR, elf + ".elf"), "--platform", "ps2", "--target", triple,
                   "--out", os.path.join(gate_build(), mode), "--no-package", "--jobs", jobs, "--host-dir", hd]
            cmd += ["--rounds", "1", "--no-translate", "--profile-frames", "1"] if mode == "interp" else \
                ["--profile-frames", str(PROFILE[elf])]
            t0 = time.time()
            with open(os.path.join(res, "build.log"), "w") as log:
                rc = subprocess.call(cmd, stdout=log, stderr=subprocess.STDOUT)
            shutil.rmtree(hd, ignore_errors=True)
            secs = time.time() - t0
            exists = os.path.exists(binary(mode, elf, triple))
            meta["build_%s_%s_%s" % (elf, mode, triple)] = "rc %d, %.0f s" % (rc, secs)
            print("doom-gate: build %s %s %s: rc %d (%.0f s)%s" % (elf, mode, triple, rc, secs,
                                                                  "" if exists else ", NO BINARY"), flush=True)
            ok = ok and rc == 0 and exists
    write_kv(os.path.join(RUNS, "recomp.tsv"), meta)
    return ok


# ------------------------------------------------------------------ run
def run_one(elf, mode):
    res = os.path.join(RUNS, "%s-%s" % (elf, mode))
    shutil.rmtree(res, ignore_errors=True)
    os.makedirs(res)
    b = binary(mode, elf)
    st = {"binary_sha256": sha256_file(b)}
    hd = fresh_host()
    cmd = [b, "--headless"] + (["--no-translate"] if mode == "interp" else [])
    if elf == "doomdemo":
        cmd += ["--frames", str(DEMO_FIELDS)]
    else:
        cmd += ["--frames", str(DOOM_FIELDS), "--pad-script", PAD, "--dump-dir", os.path.join(res, "frames"),
                "--dump-frames", ",".join(str(f) for f in DOOM_DUMPS)]
    cmd += ["--deterministic", "--host-dir", hd, "--hash-out", os.path.join(res, "hash.json"),
            "--trace", os.path.join(res, "trace.json")]
    t0 = time.time()
    with open(os.path.join(res, "stdout.txt"), "w") as o, open(os.path.join(res, "stderr.txt"), "w") as e:
        st["rc"] = subprocess.call(cmd, cwd=hd, stdout=o, stderr=e)
    st["seconds"] = "%.1f" % (time.time() - t0)
    shutil.rmtree(hd, ignore_errors=True)
    with open(os.path.join(res, "dg.txt"), "w") as f:
        f.write("".join(l + "\n" for l in dg_lines(os.path.join(res, "stdout.txt"))))
    try:
        tr = json.load(open(os.path.join(res, "trace.json")))
        st["cycles_total"], st["cycles_translated"] = tr["cycles_total"], tr["cycles_translated"]
    except (OSError, ValueError, KeyError):
        pass
    m = re.search(r"final state sha256 ([0-9a-f]{64}), stdout sha256 ([0-9a-f]{64})",
                  open(os.path.join(res, "stderr.txt"), errors="replace").read())
    if m:
        st["final_state_sha256"], st["stdout_sha256"] = m.group(1), m.group(2)
    write_kv(os.path.join(res, "run.tsv"), st)
    print("doom-gate: run %s %s: rc %s (%s s)" % (elf, mode, st["rc"], st["seconds"]), flush=True)


def cmd_run():
    for elf in ELFS:
        for mode in MODES:
            run_one(elf, mode)
    return True


# ------------------------------------------------------------------ oracle (Play!)
def oracle_key():
    patches = os.path.join(ROOT, "docker", "oracle")
    h = hashlib.sha256()
    for p in sorted(os.listdir(patches)):
        h.update((p + sha256_file(os.path.join(patches, p))).encode())
    return {"elf": sha256_file(os.path.join(ELFDIR, "doomdemo.elf")), "wad": WAD_SHA256,
            "run_sh": sha256_file(os.path.join(ROOT, "tools", "oracle", "run.sh")),
            "patches": h.hexdigest(), "oracle_image": os.environ.get("ORACLE_IMAGE", ""),
            "fields": str(ORACLE_FIELDS)}


def cmd_oracle():
    if not os.environ.get("ORACLE_IMAGE"):
        sys.exit("doom-gate: oracle needs ORACLE_IMAGE (tools/doom-gate.sh passes it)")
    out = os.path.join(RUNS, "oracle")
    key = oracle_key()
    if read_kv(os.path.join(out, "KEY")) == key and os.path.exists(os.path.join(out, "dg.txt")):
        print("doom-gate: oracle cached", flush=True)
        return True
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    hd = fresh_host()
    t0 = time.time()
    rc = subprocess.call(["sh", os.path.join(ROOT, "tools", "oracle", "run.sh"),
                          os.path.join(ELFDIR, "doomdemo.elf"), "--frames", str(ORACLE_FIELDS), "--host-dir", hd,
                          "--timeout", "1800", "--out", os.path.join(out, "play")])
    shutil.rmtree(hd, ignore_errors=True)
    lines = dg_lines(os.path.join(out, "play", "stdout.txt")) if rc == 0 else []
    with open(os.path.join(out, "dg.txt"), "w") as f:
        f.write("".join(l + "\n" for l in lines))
    # only a complete run (the demo's DGEND) becomes a cache entry
    if rc == 0 and lines and lines[-1].startswith("DGEND"):
        write_kv(os.path.join(out, "KEY"), key)
    print("doom-gate: oracle run.sh exit %d, %d DG lines (%.0f s)" % (rc, len(lines), time.time() - t0), flush=True)
    return rc == 0


# ------------------------------------------------------------------ compare
class Checks:
    def __init__(self):
        self.rows = []

    def add(self, name, ok, detail):
        self.rows.append((name, "PASS" if ok else "FAIL", detail))
        return ok

    def ok(self):
        return bool(self.rows) and all(r[1] in ("PASS", "INFO") for r in self.rows)  # INFO rows: reported, not gated


def compare_demo(c, nat, ps2, policy, mode):
    path = os.path.join(RUNS, "doomdemo-%s" % mode, "dg.txt")
    st = read_kv(os.path.join(RUNS, "doomdemo-%s" % mode, "run.tsv"))
    if not os.path.exists(path):
        c.add("doomdemo %s ran" % mode, False, "no result (run step missing)")
        return
    c.add("doomdemo %s exit" % mode, st.get("rc") == "0", "rc %s, %s s" % (st.get("rc"), st.get("seconds")))
    lines = dg_lines(path)
    ps2_lines = dg_lines(PS2_EXPECTED)
    diff = [i for i in range(max(len(lines), len(ps2_lines)))
            if i >= len(lines) or i >= len(ps2_lines) or lines[i] != ps2_lines[i]]
    c.add("P1 doomdemo %s == PS2 reference (Play!), all lines" % mode, not diff,
          "%d DG lines, %d differ%s" % (len(lines), len(diff),
                                         "" if not diff else ": first line %d: %r" % (diff[0] + 1,
                                                                                    lines[diff[0]] if diff[0] < len(lines) else None)))
    fr, order, end, other = parse_dg(lines)
    nfr, norder, nend, _ = parse_dg(nat)
    c.add("P2 doomdemo %s DGEND == native" % mode, end is not None and end == nend, end or "no DGEND")
    seq_ok = order == norder and all(fr[n][0] == nfr[n][0] for n in norder) and not other
    c.add("P2 doomdemo %s frame/gametic sequence == native" % mode, seq_ok,
          "%d frames, gametic of every frame equal" % len(order) if seq_ok else
          "frames %d vs %d native; other DG lines: %s" % (len(order), len(norder), other[:2]))
    crc_bad, listed_ok, layout, unstable = [], [], 0, 0
    for n in norder:
        if n not in fr:
            continue
        pol = policy.get(n)
        if pol is None:
            if fr[n][1] != nfr[n][1]:
                crc_bad.append(n)
        elif pol["class"] == "native-unstable":
            unstable += 1
        else:
            layout += 1
            if nfr[n][1] != pol["native_crc"]:
                crc_bad.append(n)
    c.add("P2 doomdemo %s CRC == native outside doomdemo.frames.tsv" % mode, not crc_bad,
          "%d frames exact; %d ps2-layout and %d native-unstable frames compared with the PS2 reference only%s" %
          (len(norder) - layout - unstable, layout, unstable,
           "" if not crc_bad else "; differ: %s" % " ".join(map(str, crc_bad[:20]))))
    return st


def p0_rows(c, nlog, policy):
    """P0 from doom-gate.sh's native.log; an INFO row when it was not re-run (--no-native). Returns
    whether it ran. A gate summary without the two P0 rows is not an M4 gate result (m4-gate.py)."""
    if not os.path.exists(nlog):
        c.rows.append(("P0 native reference", "INFO", "not re-run (--no-native); doomdemo.expected as committed"))
        return False
    txt = open(nlog, errors="replace").read()
    m = re.search(r"address-dependent frames under ASLR: ([0-9 ]*)", txt)
    found = [int(x) for x in (m.group(1).split() if m else [])]
    new = [n for n in found if policy.get(n, {}).get("class") != "native-unstable"]
    c.add("P0 native build == doomdemo.expected (ASLR off, 2 runs)", "DOOM_NATIVE_OK" in txt.split(),
          "DOOM_NATIVE_OK" if "DOOM_NATIVE_OK" in txt.split() else "see runs/doom-gate/native.log")
    c.add("P0 native frames that vary under ASLR are native-unstable rows", not new,
          "this run's ASLR runs: %s%s" % (found, "" if not new else "; NOT LISTED: %s (add them, DECISIONS #62)" % new))
    return True


def p4_row(c, no_oracle, odg, ps2):
    """P4: Play!'s DG lines == the PS2 reference. Under --no-oracle nothing was compared, so the row
    is INFO (reported, decides nothing here; m4-gate.py rejects such a summary), never PASS
    (review S2, DECISIONS #68)."""
    if no_oracle:
        c.rows.append(("P4 Play! == PS2 reference", "INFO", "not run (--no-oracle): nothing compared"))
    elif not os.path.exists(odg):
        c.add("P4 Play! == PS2 reference", False, "no oracle result")
    else:
        o = dg_lines(odg)
        c.add("P4 Play! == PS2 reference", o == ps2, "%d DG lines, %s" % (len(o), "identical" if o == ps2 else "DIFFER"))


def cmd_compare(strict_state, no_oracle, skip_build=False):
    c = Checks()
    meta = read_kv(os.path.join(RUNS, "recomp.tsv"))
    nat = dg_lines(EXPECTED)
    ps2 = dg_lines(PS2_EXPECTED)
    policy = load_policy()
    # P3: the committed references agree with the policy file.
    nfr, _, nend, _ = parse_dg(nat)
    pfr, porder, pend, _ = parse_dg(ps2)
    bad = []
    for n in porder:
        pol = policy.get(n)
        if pfr[n][0] != nfr.get(n, (None,))[0]:
            bad.append("%d gametic" % n)
        elif pol is None and pfr[n][1] != nfr[n][1]:
            bad.append("%d unlisted" % n)
        elif pol is not None and (pol["native_crc"] != nfr[n][1] or pol["ps2_crc"] != pfr[n][1]):
            bad.append("%d recorded crc" % n)
        elif pol is not None and pol["class"] == "ps2-layout" and pfr[n][1] == nfr[n][1]:
            bad.append("%d layout row equal" % n)
    addrdep = [int(l) for l in open(ADDRDEP) if l.strip()]
    miss = [n for n in addrdep if policy.get(n, {}).get("class") != "native-unstable"]
    classes = {}
    for p in policy.values():
        classes[p["class"]] = classes.get(p["class"], 0) + 1
    c.add("P3 committed references consistent", not bad and not miss and pend == nend and
          set(classes) <= {"native-unstable", "ps2-layout"},
          "doomdemo.ps2.expected vs doomdemo.expected: %d frames, CRC differs exactly on the listed frames; "
          "frames.tsv: %s; addrdep %s all native-unstable%s" %
          (len(porder), ", ".join("%d %s" % (v, k) for k, v in sorted(classes.items())), addrdep,
           "" if not bad and not miss else "; problems: %s %s" % (bad[:10], miss)))
    # P0: the native reference was rebuilt and re-run by doom-gate.sh (tools/doom-native.sh run).
    native = p0_rows(c, os.path.join(RUNS, "native.log"), policy)
    # P4: Play!.
    p4_row(c, no_oracle, os.path.join(RUNS, "oracle", "dg.txt"), ps2)
    # P1/P2 per mode, P5.
    sts = {m: compare_demo(c, nat, ps2, policy, m) or {} for m in MODES}
    same_out = all(os.path.exists(os.path.join(RUNS, "doomdemo-%s" % m, "stdout.txt")) for m in MODES) and \
        open(os.path.join(RUNS, "doomdemo-interp", "stdout.txt"), "rb").read() == \
        open(os.path.join(RUNS, "doomdemo-translated", "stdout.txt"), "rb").read()
    fs = [sts[m].get("final_state_sha256") for m in MODES]
    c.add("P5 doomdemo interp == translated", same_out and fs[0] is not None and fs[0] == fs[1],
          "stdout identical: %s; final state %s / %s" % (same_out, (fs[0] or "-")[:16], (fs[1] or "-")[:16]))
    t = sts["translated"]
    cov = int(t.get("cycles_translated", 0)) / max(1, int(t.get("cycles_total", 1)))
    c.add("P5 doomdemo translated coverage >= %.0f%%" % (COVERAGE_MIN * 100), cov >= COVERAGE_MIN,
          "%s / %s = %.4f%%" % (t.get("cycles_translated", "-"), t.get("cycles_total", "-"), cov * 100))
    # P6: doom.elf smoke.
    smoke(c, strict_state)
    write_summary(c, meta, strict_state, no_oracle, sts, native, skip_build)
    return c.ok()


def frame_pixels_sha(path):
    w, h, rows = S.read_png(path)
    return hashlib.sha256(b"%dx%d:" % (w, h) + b"".join(bytes(r) for r in rows)).hexdigest()


def smoke(c, strict_state):
    golden = read_kv(GOLDEN)
    st = {}
    for m in MODES:
        res = os.path.join(RUNS, "doom-%s" % m)
        s = read_kv(os.path.join(res, "run.tsv"))
        st[m] = s
        if not s:
            c.add("P6 doom %s ran" % m, False, "no result")
            continue
        err = open(os.path.join(res, "stderr.txt"), errors="replace").read()
        bad = [l for l in err.splitlines() if BAD_LINE.search(l)]
        out = open(os.path.join(res, "stdout.txt"), errors="replace").read()
        dge = [l for l in out.splitlines() if l.startswith("DGERROR")]
        c.add("P6 doom %s boots and runs %d fields" % (m, DOOM_FIELDS), s.get("rc") == "0" and not bad and not dge,
              "rc %s, %s s%s" % (s.get("rc"), s.get("seconds"), "" if not bad and not dge else "; " + str((bad + dge)[:3])))
        cov = int(s.get("cycles_translated", 0)) / max(1, int(s.get("cycles_total", 1)))
        if m == "translated":
            c.add("P6 doom translated coverage >= %.0f%%" % (COVERAGE_MIN * 100), cov >= COVERAGE_MIN, "%.4f%%" % (cov * 100))
    a, b = (os.path.join(RUNS, "doom-%s" % m) for m in MODES)
    if not (st["interp"] and st["translated"]):
        return
    same_out = open(os.path.join(a, "stdout.txt"), "rb").read() == open(os.path.join(b, "stdout.txt"), "rb").read()
    shas = {}
    for m, d in zip(MODES, (a, b)):
        shas[m] = {}
        for f in DOOM_DUMPS:
            p = os.path.join(d, "frames", "frame_%04d.png" % f)
            shas[m][f] = frame_pixels_sha(p) if os.path.exists(p) else None
    same_pics = all(shas["interp"][f] is not None and shas["interp"][f] == shas["translated"][f] for f in DOOM_DUMPS)
    c.add("P6 doom interp == translated (stdout, pictures %s)" % ",".join(map(str, DOOM_DUMPS)), same_out and same_pics,
          "stdout identical: %s; pictures identical: %s" % (same_out, same_pics))
    g = golden.get("menu_%d" % MENU_FIELD)
    c.add("P6 doom main menu open at field %d (golden picture)" % MENU_FIELD,
          g is not None and all(shas[m][MENU_FIELD] == g for m in MODES),
          "decoded-pixel sha256 %s, golden %s" % ((shas["translated"][MENU_FIELD] or "-")[:16], (g or "missing")[:16]))
    fs = [st[m].get("final_state_sha256", "-") for m in MODES]
    if strict_state:
        c.add("P6 doom interp == translated final state (--strict-state)", fs[0] == fs[1], "%s / %s" % (fs[0][:16], fs[1][:16]))
    else:
        c.rows.append(("P6 doom final state interp vs translated (not gated: --strict-state off, M4.5a timer drift)",
                       "INFO", "%s / %s, cycles %s / %s" % (fs[0][:16], fs[1][:16], st["interp"].get("cycles_total"),
                                                           st["translated"].get("cycles_total"))))


def write_summary(c, meta, strict_state, no_oracle, sts, native=True, skip_build=False):
    md = ["# Doom gate (M4.5, DECISIONS #62)", "",
          "- recomp: `%s` sha256 `%s`" % (meta.get("recomp", "?"), meta.get("recomp_sha256", "?")),
          "- checkout: commit `%s`, dirty: %s" % (meta.get("commit", "?"), meta.get("dirty", "?")),
          "- doomdemo.elf `%s`, doom.elf `%s`, freedoom2.wad `%s`" %
          (meta.get("doomdemo_elf_sha256", "?")[:16], meta.get("doom_elf_sha256", "?")[:16], meta.get("wad_sha256", "?")[:16]),
          # m4-gate.py --reuse-doom reads this line: an M4 gate result needs all four (DECISIONS #68).
          "- options: strict-state %s, oracle %s, native %s, build %s" % (
              "on" if strict_state else "off", "skipped" if no_oracle else "run/cached",
              "re-run" if native else "not re-run (--no-native)", "skipped (--skip-build)" if skip_build else "fresh"),
          ""]
    for m in MODES:
        s = sts.get(m) or {}
        md.append("- doomdemo %s: binary `%s`, final state `%s`" % (m, s.get("binary_sha256", "-")[:16],
                                                                    s.get("final_state_sha256", "-")))
    md += ["", "| check | result | detail |", "|---|---|---|"]
    md += ["| %s | %s | %s |" % r for r in c.rows]
    md += ["", "DOOM_GATE_OK" if c.ok() else "DOOM_GATE_FAIL"]
    os.makedirs(RUNS, exist_ok=True)
    open(os.path.join(RUNS, "summary.md"), "w").write("\n".join(md) + "\n")
    print("\n".join(md))


# ------------------------------------------------------------------ pixel evidence
def png_to_buffer(path):
    """recomp's 640x448 frame dump -> the 320x200 0x00RRGGBB buffer (little-endian bytes) the
    layer uploaded: the texture is drawn as one nearest-filtered sprite, 2x horizontally and 2.24x
    vertically, so sampling each texel's centre row recovers it exactly (checked by CRC)."""
    w, h, rows = S.read_png(path)
    if (w, h) != (640, 448):
        raise ValueError("%s: %dx%d, expected 640x448" % (path, w, h))
    out = bytearray(320 * 200 * 4)
    for r in range(200):
        row = rows[(2 * r + 1) * 448 // 400]
        for x in range(320):
            o = (r * 320 + x) * 4
            p = 3 * (2 * x)
            out[o], out[o + 1], out[o + 2] = row[p + 2], row[p + 1], row[p]
    return bytes(out)


def buffer_img(buf):
    rows = []
    for r in range(200):
        line = bytearray(960)
        seg = buf[r * 1280:(r + 1) * 1280]
        line[0::3], line[1::3], line[2::3] = seg[2::4], seg[1::4], seg[0::4]
        rows.append(line)
    return 320, 200, rows


def cmd_pixels(dump_dir, raw_dir, frames, recomp_dg, out_tsv):
    """dump_dir holds recomp frame_NNNN.png of every field (or a window); each is converted and
    matched by CRC to the recomp DGFRAME it shows."""
    fr, _, _, _ = parse_dg(dg_lines(recomp_dg))
    want = {fr[n][1]: n for n in frames}
    found = {}
    for name in sorted(os.listdir(dump_dir)):
        if not name.endswith(".png"):
            continue
        buf = png_to_buffer(os.path.join(dump_dir, name))
        crc = "%08x" % (zlib.crc32(buf) & 0xFFFFFFFF)
        if crc in want and want[crc] not in found:
            found[want[crc]] = (name, buf)
    lines = ["frame\tfield_png\trecomp_crc\tnative_crc\tpixels\tbbox\tssim_luma\tssim_rgb"]
    for n in frames:
        if n not in found:
            lines.append("%d\tNOT_FOUND\t%s\t-\t-\t-\t-\t-" % (n, fr[n][1]))
            continue
        name, buf = found[n]
        nat = open(os.path.join(raw_dir, "dg_%04d.raw" % n), "rb").read()
        ncrc = "%08x" % (zlib.crc32(nat) & 0xFFFFFFFF)
        diff = [i for i in range(320 * 200) if buf[4 * i:4 * i + 4] != nat[4 * i:4 * i + 4]]
        if diff:
            xs, ys = [i % 320 for i in diff], [i // 320 for i in diff]
            bbox = "x%d-%d,y%d-%d" % (min(xs), max(xs), min(ys), max(ys))
        else:
            bbox = "-"
        a, b = buffer_img(buf), buffer_img(nat)
        lines.append("%d\t%s\t%s\t%s\t%d\t%s\t%.6f\t%.6f" % (n, name, fr[n][1], ncrc, len(diff), bbox,
                                                           S.ssim(a, b, "luma"), S.ssim(a, b, "rgb")))
    open(out_tsv, "w").write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return all("NOT_FOUND" not in l for l in lines)


# ------------------------------------------------------------------ Windows package
CHECK_PS1 = r'''# Doom gate, Windows half (M4.5, docs/doom-gate.md). Run on Windows 11 from this folder:
#
#   powershell -ExecutionPolicy Bypass -File .\check.ps1 [-SkipInterp]
#
# Runs the cross-built binaries with the same arguments the Linux gate used, each on a fresh copy
# of freedoom2.wad, and compares with the Linux results in expected\ (same recomp build):
#   1. doomdemo.exe translated: DG lines == expected\doomdemo.dg (== the PS2 reference), hash.json
#      byte-identical to the Linux run's
#   2. doomdemo.exe --no-translate (everything in the interpreter; ~6 min on the Linux host):
#      DG lines == expected\doomdemo.dg
#   3. doom.exe translated, pad script (Start at field 300), 600 fields: stdout and hash.json
#      identical to Linux, field 400 dump present
# Prints DOOM_WIN_OK or DOOM_WIN_FAIL, writes results\summary.txt.
param([switch]$SkipInterp)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$res = Join-Path $here 'results'
Remove-Item -Recurse -Force $res -ErrorAction SilentlyContinue
New-Item -ItemType Directory $res | Out-Null
$fail = 0
$log = @()
function Say($s) { Write-Host $s; $script:log += $s }
function Fresh() {
    $d = Join-Path ([System.IO.Path]::GetTempPath()) ('doom-host-' + [guid]::NewGuid())
    New-Item -ItemType Directory $d | Out-Null
    Copy-Item (Join-Path $here 'freedoom2.wad') $d
    return $d
}
function Run($exe, $name, $extra) {
    $hd = Fresh
    $o = Join-Path $res $name
    New-Item -ItemType Directory $o | Out-Null
    $a = @('--headless') + $extra + @('--deterministic', '--host-dir', $hd, '--hash-out', (Join-Path $o 'hash.json'))
    # Start-Process joins the arguments with spaces: quote the ones that contain any (paths)
    $a = @($a | ForEach-Object { if ("$_" -match '\s') { '"' + $_ + '"' } else { "$_" } })
    $t0 = Get-Date
    $p = Start-Process -FilePath (Join-Path $here $exe) -ArgumentList $a -WorkingDirectory $hd -NoNewWindow -Wait -PassThru `
        -RedirectStandardOutput (Join-Path $o 'stdout.txt') -RedirectStandardError (Join-Path $o 'stderr.txt')
    $secs = '{0:N1}' -f ((Get-Date) - $t0).TotalSeconds
    Remove-Item -Recurse -Force $hd
    Say "$name : exit $($p.ExitCode), $secs s"
    return @{ dir = $o; rc = $p.ExitCode }
}
function DG($path) { if (Test-Path $path) { @(Get-Content $path | Where-Object { $_ -like 'DG*' }) } else { @() } }
function Same($a, $b) { (Test-Path $a) -and (Test-Path $b) -and ((Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash) }
function Differs($want, $got) { ($got.Count -ne $want.Count) -or ($got.Count -gt 0 -and (Compare-Object $want $got -SyncWindow 0)) }
$exp = Join-Path $here 'expected'
$want = DG (Join-Path $exp 'doomdemo.dg')

$r = Run 'doomdemo.exe' 'doomdemo-translated' @('--frames', '6000')
$got = DG (Join-Path $r.dir 'stdout.txt')
if ($r.rc -ne 0 -or (Differs $want $got)) { $fail++; Say "FAIL doomdemo translated: DG lines differ ($($got.Count) lines, expected $($want.Count))" }
else { Say "ok   doomdemo translated: $($got.Count) DG lines == Linux" }
if (Same (Join-Path $r.dir 'hash.json') (Join-Path $exp 'doomdemo-translated.hash.json')) { Say 'ok   doomdemo translated: hash.json == Linux' }
else { $fail++; Say 'FAIL doomdemo translated: hash.json differs from Linux' }

if (-not $SkipInterp) {
    $r = Run 'doomdemo.exe' 'doomdemo-interp' @('--no-translate', '--frames', '6000')
    $got = DG (Join-Path $r.dir 'stdout.txt')
    if ($r.rc -ne 0 -or (Differs $want $got)) { $fail++; Say "FAIL doomdemo --no-translate: DG lines differ ($($got.Count) lines, expected $($want.Count))" }
    else { Say "ok   doomdemo --no-translate: $($got.Count) DG lines == Linux" }
} else { Say 'skip doomdemo --no-translate (-SkipInterp)' }

$r = Run 'doom.exe' 'doom-translated' @('--frames', '600', '--pad-script', (Join-Path $here 'doom-menu.pad'),
    '--dump-dir', (Join-Path $res 'doom-frames'), '--dump-frames', '300,400,600')
if ($r.rc -ne 0) { $fail++; Say "FAIL doom: exit $($r.rc)" }
if (Same (Join-Path $r.dir 'stdout.txt') (Join-Path $exp 'doom-translated.stdout.txt')) { Say 'ok   doom: stdout == Linux' }
else { $fail++; Say 'FAIL doom: stdout differs from Linux' }
if (Same (Join-Path $r.dir 'hash.json') (Join-Path $exp 'doom-translated.hash.json')) { Say 'ok   doom: hash.json == Linux' }
else { $fail++; Say 'FAIL doom: hash.json differs from Linux' }
if (Test-Path (Join-Path $res 'doom-frames\frame_0400.png')) { Say 'ok   doom: field 400 dumped (main menu, results\doom-frames)' }
else { $fail++; Say 'FAIL doom: no frame_0400.png' }

$verdict = if ($fail -eq 0) { 'DOOM_WIN_OK' } else { "DOOM_WIN_FAIL ($fail)" }
Say $verdict
$log | Set-Content -Encoding ascii (Join-Path $res 'summary.txt')
if ($fail -ne 0) { exit 1 }
'''


# The GPL-2 game code in doomdemo.exe / doom.exe travels with its licence and the way to its source
# (review N6, DECISIONS #68): our layer's files themselves, doomgeneric by archive URL, commit and
# identity (tools/doom-archive-check.sh).
LAYER_FILES = ["tests/elf/doom/LICENSE", "tests/elf/doom/doomgeneric_ps2.c", "tests/elf/doom/dg_common.h",
               "tests/elf/doom/engine.list", "tests/elf/doom.mk", "tools/doom-archive-check.sh"]


def gpl_source(out, meta):
    shutil.copy(os.path.join(DOOM, "LICENSE"), os.path.join(out, "DOOM-LICENSE-GPL-2.txt"))
    chk = open(os.path.join(ROOT, "tools", "doom-archive-check.sh")).read()
    pin = {k: re.search(r"^%s=([0-9a-f]+)$" % k, chk, re.M).group(1) for k in ("DG_COMMIT", "DG_SHA256", "DG_TREE_SHA256")}
    src = os.path.join(out, "source")
    lines = []
    for rel in LAYER_FILES:
        dst = os.path.join(src, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy(os.path.join(ROOT, rel), dst)
        lines.append("  %s  source/%s" % (sha256_file(dst), rel))
    with open(os.path.join(out, "SOURCE.txt"), "w", newline="\r\n") as f:
        f.write("Source of the GPL-2 programs in this package (doomdemo.exe, doom.exe)\n\n"
                "doomdemo.exe and doom.exe are recomp translations of doomdemo.elf and doom.elf: the Doom engine\n"
                "doomgeneric, unmodified, plus recomp's own PS2 platform layer, both under the GNU General Public\n"
                "License version 2 (DOOM-LICENSE-GPL-2.txt). Their corresponding source:\n\n"
                "1. doomgeneric (engine), https://github.com/ozkl/doomgeneric\n"
                "   commit %s\n"
                "   archive https://github.com/ozkl/doomgeneric/archive/%s.tar.gz\n"
                "   archive sha256 %s (as first fetched)\n"
                "   tree sha256 %s (identity of the unpacked tree; see source/tools/doom-archive-check.sh)\n"
                "   Built: the files listed in source/tests/elf/doom/engine.list, as source/tests/elf/doom.mk builds them.\n\n"
                "2. recomp's PS2 platform layer, tests/elf/doom/ (GPL-2, its LICENSE), and the two recomp build\n"
                "   files that fetch, check and compile the engine and the layer (tests/elf/doom.mk,\n"
                "   tools/doom-archive-check.sh; recomp's own files, not relicensed by being included here),\n"
                "   from the recomp repository at commit %s (dirty: %s), included under source/:\n"
                % (pin["DG_COMMIT"], pin["DG_COMMIT"], pin["DG_SHA256"], pin["DG_TREE_SHA256"], meta.get("commit"), meta.get("dirty"))
                + "\n".join(lines) + "\n\n"
                "The ELFs also link ps2sdk, gsKit/dmaKit (AFL-2.0) and newlib: https://github.com/ps2dev .\n"
                "The IWAD freedoom2.wad is Freedoom 0.13.0 (BSD-3-Clause, FREEDOOM-COPYING.txt).\n")


def cmd_winpkg():
    out = os.path.join(ROOT, "out", "doom-win")
    shutil.rmtree(out, ignore_errors=True)
    exp = os.path.join(out, "expected")
    os.makedirs(exp)
    for elf in ELFS:
        b = binary("translated", elf, "x86_64-windows")
        if not os.path.exists(b):
            sys.exit("doom-gate: %s missing (doom-gate.sh --windows builds it)" % b)
        shutil.copy(b, os.path.join(out, elf + ".exe"))
    for f in ("freedoom2.wad", "COPYING.txt", "CREDITS.txt"):
        shutil.copy(os.path.join(WADDIR, f), os.path.join(out, f if f.endswith(".wad") else "FREEDOOM-" + f))
    shutil.copy(PAD, os.path.join(out, "doom-menu.pad"))
    shutil.copy(os.path.join(RUNS, "doomdemo-translated", "dg.txt"), os.path.join(exp, "doomdemo.dg"))
    shutil.copy(os.path.join(RUNS, "doomdemo-translated", "hash.json"), os.path.join(exp, "doomdemo-translated.hash.json"))
    shutil.copy(os.path.join(RUNS, "doom-translated", "stdout.txt"), os.path.join(exp, "doom-translated.stdout.txt"))
    shutil.copy(os.path.join(RUNS, "doom-translated", "hash.json"), os.path.join(exp, "doom-translated.hash.json"))
    with open(os.path.join(out, "check.ps1"), "w", newline="\r\n") as f:
        f.write(CHECK_PS1)
    meta = read_kv(os.path.join(RUNS, "recomp.tsv"))
    gpl_source(out, meta)
    with open(os.path.join(out, "README.txt"), "w", newline="\r\n") as f:
        f.write("recomp (Grenadine) Doom gate, Windows package (M4.5, docs/doom-gate.md)\n\n"
                "Run: powershell -ExecutionPolicy Bypass -File .\\check.ps1   -> DOOM_WIN_OK / DOOM_WIN_FAIL\n\n"
                "recomp commit %s (dirty: %s), recomp sha256 %s\n"
                "doomdemo.elf %s, doom.elf %s\n"
                "freedoom2.wad: Freedoom 0.13.0 (BSD-3-Clause, FREEDOOM-COPYING.txt, FREEDOOM-CREDITS.txt)\n"
                "doomdemo.exe / doom.exe: recomp builds of doomgeneric (GPL-2) + recomp's GPL-2 platform layer: "
                "GPL-2 text in DOOM-LICENSE-GPL-2.txt, where the source is in SOURCE.txt (the layer's own "
                "source and build files are included under source/)\n" % (meta.get("commit"), meta.get("dirty"), meta.get("recomp_sha256"),
                                               meta.get("doomdemo_elf_sha256"), meta.get("doom_elf_sha256")))
    with open(os.path.join(out, "SHA256SUMS"), "w") as f:
        for base, _, files in sorted(os.walk(out)):
            for n in sorted(files):
                if n == "SHA256SUMS":
                    continue
                p = os.path.join(base, n)
                f.write("%s  %s\n" % (sha256_file(p), os.path.relpath(p, out).replace(os.sep, "/")))
    z = os.path.join(ROOT, "out", "doom-win.zip")
    if os.path.exists(z):
        os.remove(z)
    shutil.make_archive(z[:-4], "zip", os.path.join(ROOT, "out"), "doom-win")
    print("doom-gate: Windows package %s, zip %s sha256 %s" % (out, z, sha256_file(z)))
    return True


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    cmd, rest = argv[0], argv[1:]
    if cmd == "build":
        return 0 if cmd_build("--windows" in rest) else 1
    if cmd == "run":
        return 0 if cmd_run() else 1
    if cmd == "oracle":
        return 0 if cmd_oracle() else 1
    if cmd == "compare":
        # Strict by default since the M4.5a timer fix (DECISIONS #61); --no-strict-state only for diagnosis.
        ok = cmd_compare("--no-strict-state" not in rest and os.environ.get("DOOM_STRICT_STATE") != "0", "--no-oracle" in rest,
                         "--skip-build" in rest)
        return 0 if ok else 1
    if cmd == "pixels":
        if len(rest) != 5:
            sys.exit("usage: doom-gate.py pixels <dump dir> <native raw dir> <frame,...> <recomp dg.txt> <out.tsv>")
        return 0 if cmd_pixels(rest[0], rest[1], [int(x) for x in rest[2].split(",")], rest[3], rest[4]) else 1
    if cmd == "winpkg":
        return 0 if cmd_winpkg() else 1
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
