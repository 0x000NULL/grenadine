#!/usr/bin/env python3
"""M4 gate (PLAN.md "M4 IOP HLE", STATUS.md M4.6, DECISIONS #63). Python 3 stdlib. Driven by
tools/m4-gate.sh, which runs each step where it belongs, under the heavy-work slots:

  m4-gate.py meta                       (build container)
      sha256 of $BUILD_DIR/linux-release/recomp (the binary the Doom gate and the packages use) and
      $BUILD_DIR/linux-check/recomp (the one ctest ran) -> runs/m4-gate/meta.tsv.
  m4-gate.py collect                    (build container, title slot)
      reads the M4 e2e artifacts `make check` / ctest left in $BUILD_DIR/linux-check/e2e (samples
      runner samples.json, hash.json, the --audio-wav dumps through tools/wav-stats.py, the run
      stderr's audio line, the e2e card folder) and re-runs the built mctest twice per mode on one
      fresh card folder (persistence) -> runs/m4-gate/facts.json. Measures; decides nothing.
  m4-gate.py winbuild                   (build container, build slot)
      x86_64-linux and x86_64-windows translated builds of padscript, audtone and mctest into
      $BUILD_DIR/m4-win/<prog> (one --out per program: the Windows build reuses the converged
      inventory of the Linux one, as the Doom gate does).
  m4-gate.py winref                     (build container, title slot)
      the Linux binaries of those builds, run exactly as the Windows check scripts run theirs ->
      out/m4-win/<check>/expected/ (stdout, hash.json, WAV sha256, card file sha256s).
  m4-gate.py winpkg                     (build container)
      out/m4-win/<check>/ + out/m4-win/<check>.zip for pad, audio, memcard and doom (doom = the
      Doom gate's out/doom-win of the same recomp build), manifest.tsv, and the combined
      out/m4-win/m4-win.zip = the four zips + check-all.ps1 (one Windows round trip).
  m4-gate.py summary                    (host: needs git)
      every row -> runs/m4-gate/summary.{md,tsv} and docs/m4-results.md; prints M4_LINUX_OK /
      M4_LINUX_FAIL, then M4_GATE_OK / M4_GATE_FAIL as the last line (rules: DECISIONS #63).

Rows (summary): 1 make check; 2 M4.1 pad; 3 M4.2 audio; 4 M4.3 memory card; 5 Doom (imported
from runs/doom-gate/summary.md); 6 interp == translated final state; 7 Windows (docs/m4-windows.tsv,
with commit and staleness); 8 legal.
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

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUNS = os.path.join(ROOT, "runs", "m4-gate")
SAMPLES = os.path.join(ROOT, "tests", "elf", "bin", "samples")
WINOUT = os.path.join(ROOT, "out", "m4-win")
DOOM_RUNS = os.path.join(ROOT, "runs", "doom-gate")
RECORD = os.path.join(ROOT, "docs", "m4-windows.tsv")
RESULTS_DOC = os.path.join(ROOT, "docs", "m4-results.md")
RMS_MIN = 0.05            # tests/e2e/audio.cmake's non-silence threshold
AUDTONE_MIN_S = 60.0      # PLAN M4.2: 60 s without an underrun
COVERAGE_MIN = 0.99
SAVE_SHA = "5456172ec85b9a8ae250eb177483eb921115de37966968f0bdd2f1eb4c7477a9"   # tests/e2e/memcard.cmake
ICON_SHA = "ee6dd05646f3aeafa54818f1486692e13f8e70538a0f3bd286671bb77e6f80c7"
CARD_FILES = ["mc0/RECOMP-MCTEST/icon.sys", "mc0/RECOMP-MCTEST/save.dat"]
# The M4 tests of `make check` (CMakeLists.txt) the gate reads.
M4_TESTS = ["e2e_pad_script_interp", "e2e_pad_script_translated", "e2e_audio", "e2e_memcard_interp",
            "e2e_memcard_translated", "e2e_clock_modes", "samples_gate"]
# Windows checks: package folder, program, frames, OK token. Paths whose change since a result's
# commit makes that result stale (DECISIONS #63): the product + the check's own inputs.
PRODUCT = ["src", "runtime", "platforms", "cmake", "CMakeLists.txt", "CMakePresets.json", "third_party",
           "docker/build.Dockerfile"]
# The scripts that write each check's check.ps1 (and check-all.ps1) are in its scope too: a weakened
# check script makes a recorded OK stale (review N8, DECISIONS #68). audio-live is a person's
# judgement of the sound, not of a script, and keeps its own scope (#63).
WIN_GENERATORS = {"pad": ["tools/m4-gate.py"], "audio": ["tools/m4-gate.py"], "audio-live": [],
                  "memcard": ["tools/m4-gate.py"], "doom": ["tools/m4-gate.py", "tools/doom-gate.py"]}
WIN_CHECKS = {
    "pad": {"token": "M41_WIN_OK", "scope": PRODUCT + ["tests/elf/bin/samples/padscript.elf",
            "tests/elf/bin/samples/padscript.pad", "tests/elf/bin/samples/padscript.expected"]},
    "audio": {"token": "M42_WIN_OK", "scope": PRODUCT + ["tests/elf/bin/samples/audtone.elf",
              "tests/elf/bin/samples/audtone.expected"]},
    # Live waveOut output judged by ear: stale only when the live-output path or the program changes.
    "audio-live": {"token": "APPROVED", "scope": ["platforms/ps2/src/iop/audio_live.cpp",
                   "platforms/ps2/src/iop/audio_out.cpp", "platforms/ps2/include/ps2/iop/audio.h",
                   "tests/elf/bin/samples/audtone.elf"]},
    "memcard": {"token": "M43_WIN_OK", "scope": PRODUCT + ["tests/elf/bin/samples/mctest.elf",
                "tests/elf/bin/samples/mctest.expected", "tests/elf/bin/samples/mctest_run2.expected"]},
    "doom": {"token": "DOOM_WIN_OK", "scope": PRODUCT + ["tests/elf/bin/doom", "tests/elf/doom/doom-menu.pad",
             "tests/elf/doom/doomdemo.ps2.expected"]},
}
for _check, _gens in WIN_GENERATORS.items():
    WIN_CHECKS[_check]["scope"] = WIN_CHECKS[_check]["scope"] + _gens
# audtone plays 68 s (4076 fields; DECISIONS #64) and exits by itself: 4500 = audtone.run's guard.
WIN_PROGS = {"pad": ("padscript", 300), "audio": ("audtone", 4500), "memcard": ("mctest", 600)}
DET_PROGRAMS = ["padscript", "audtone", "playwav", "playwav2", "mctest", "clockmodes", "doomdemo", "doom"]


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def write_kv(path, kv):
    if os.path.exists(path):
        os.remove(path)
    with open(path, "w") as f:
        for k, v in kv.items():
            f.write("%s\t%s\n" % (k, v))


def read_kv(path):
    try:
        with open(path) as f:
            return dict(l.rstrip("\n").split("\t", 1) for l in f if "\t" in l)
    except OSError:
        return {}


def build_dir():
    bd = os.environ.get("BUILD_DIR", "build")
    return bd if os.path.isabs(bd) else os.path.join(ROOT, bd)


def e2e(*p):
    return os.path.join(build_dir(), "linux-check", "e2e", *p)


def load_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


# ------------------------------------------------------------------ meta (container)
def cmd_meta():
    os.makedirs(RUNS, exist_ok=True)
    kv = {}
    for k, sub in (("recomp_sha256", "linux-release"), ("recomp_check_sha256", "linux-check")):
        p = os.path.join(build_dir(), sub, "recomp")
        kv[k] = sha256_file(p) if os.path.exists(p) else "missing"
        kv[k.replace("sha256", "path")] = p
    write_kv(os.path.join(RUNS, "meta.tsv"), kv)
    for k, v in kv.items():
        print("%s %s" % (k, v))
    return True


# ------------------------------------------------------------------ collect (container)
def samples_rows(path):
    """samples.json -> {"sample/mode": row} (src/verify/samples.cpp's report); summary turns keys into tuples."""
    j = load_json(path)
    if not j:
        return {}
    return {"%s/%s" % (r["sample"], r["mode"]): {k: r.get(k) for k in (
        "pass", "deterministic", "expected", "frame_records", "state_sha256", "stdout_sha256", "exits",
        "coverage", "error", "frames")} for r in j.get("results", [])}


def wav_stats(path):
    out = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "wav-stats.py"), path],
                         capture_output=True, text=True).stdout
    return dict(l.split(" ", 1) for l in out.splitlines() if " " in l)


def card_tree(card):
    files, entries = {}, []
    for base, dirs, names in os.walk(card):
        for n in sorted(dirs + names):
            p = os.path.join(base, n)
            rel = os.path.relpath(p, card).replace(os.sep, "/")
            entries.append(rel)
            if os.path.isfile(p):
                files[rel] = {"size": os.path.getsize(p), "sha256": sha256_file(p)}
    return {"entries": sorted(entries), "files": files}


def mc_persistence(mode):
    """The built mctest of e2e_memcard_<mode>, twice on one fresh card folder (tests/e2e/memcard.cmake step 2)."""
    b = e2e("memcard", mode, "work", mode, "mctest", "build", "x86_64-linux", "mctest")
    res = {"binary": b}
    if not os.path.exists(b):
        res["error"] = "no binary"
        return res
    res["binary_sha256"] = sha256_file(b)
    tmp = tempfile.mkdtemp(prefix="m4gate-mc-")
    card, host = os.path.join(tmp, "card"), os.path.join(tmp, "host")
    os.makedirs(host)
    args = [b, "--headless", "--deterministic", "--frames", "600", "--mc-dir", card, "--host-dir", host]
    if mode == "interp":
        args.append("--no-translate")
    for run, want in ((1, "mctest.expected"), (2, "mctest_run2.expected")):
        p = subprocess.run(args, capture_output=True, timeout=600)
        exp = open(os.path.join(SAMPLES, want), "rb").read()
        res["run%d" % run] = {"rc": p.returncode, "stdout_equal": p.stdout == exp, "expected": want,
                              "stdout_bytes": len(p.stdout)}
    res["card"] = card_tree(card)
    shutil.rmtree(tmp, ignore_errors=True)
    return res


def cmd_collect():
    os.makedirs(RUNS, exist_ok=True)
    f = {"build_dir": build_dir()}
    f["pad_script"] = {m: samples_rows(e2e("pad_script", m, "work", "samples.json")) for m in ("interp", "translated")}
    f["samples_gate"] = samples_rows(e2e("samples-gate", "samples.json"))
    try:
        f["samples_floor"] = int(open(os.path.join(SAMPLES, "FLOOR")).read().split()[0])
    except (OSError, ValueError, IndexError):
        f["samples_floor"] = None
    f["pad_file_sha256"] = sha256_file(os.path.join(SAMPLES, "padscript.pad"))
    # audio
    f["audio"] = samples_rows(e2e("audio", "work", "samples.json"))
    wavs = {}
    for p in ("audtone", "playwav", "playwav2"):
        for m in ("interp", "translated"):
            for r in (1, 2):
                rd = e2e("audio", "work", m, p, "runs", "run%d" % r)
                w = os.path.join(rd, "audio.wav")
                ent = {"exists": os.path.exists(w)}
                if ent["exists"]:
                    ent.update(wav_stats(w))
                try:
                    m_ = re.search(r"recomp: audio: [^\n]*", open(os.path.join(rd, "stdout.err"), errors="replace").read())
                    ent["audio_line"] = m_.group(0) if m_ else None
                except OSError:
                    ent["audio_line"] = None
                wavs["%s/%s/run%d" % (p, m, r)] = ent
    f["wavs"] = wavs
    # memory card
    f["memcard"] = {m: samples_rows(e2e("memcard", m, "work", "samples.json")) for m in ("interp", "translated")}
    f["memcard_e2e_card"] = {m: card_tree(e2e("memcard", m, "card")) for m in ("interp", "translated")}
    f["mc_persistence"] = {m: mc_persistence(m) for m in ("interp", "translated")}
    # clockmodes: one build, both modes, hash.json identical apart from "mode" (tests/e2e/clock_modes.cmake)
    cm = {}
    for m in ("interp", "translated"):
        j = load_json(e2e("clock_modes", "%s.hash.json" % m))
        if j:
            cm[m] = {"state_sha256": j.get("final", {}).get("state_sha256"), "records": len(j.get("frames", [])),
                     "body": json.dumps({k: v for k, v in j.items() if k != "mode"}, sort_keys=True)}
    if len(cm) == 2:
        cm["body_equal"] = cm["interp"].pop("body") == cm["translated"].pop("body")
    f["clockmodes"] = cm
    out = os.path.join(RUNS, "facts.json")
    if os.path.exists(out):
        os.remove(out)
    with open(out, "w") as fo:
        json.dump(f, fo, indent=1, sort_keys=True)
    print("m4-gate: facts -> %s" % out)
    return True


# ------------------------------------------------------------------ Windows packages (container)
def win_out(check):
    return os.path.join(build_dir(), "m4-win", WIN_PROGS[check][0])


def win_bin(check, triple):
    prog = WIN_PROGS[check][0]
    return os.path.join(win_out(check), prog, triple, prog + (".exe" if triple == "x86_64-windows" else ""))


def cmd_winbuild():
    recomp = os.path.join(build_dir(), "linux-release", "recomp")
    if not os.path.exists(recomp):
        sys.exit("m4-gate: no recomp at %s" % recomp)
    os.makedirs(os.path.join(RUNS, "winbuild"), exist_ok=True)
    ok = True
    jobs = os.environ.get("RECOMP_JOBS", "8")
    for check, (prog, frames) in sorted(WIN_PROGS.items()):
        shutil.rmtree(win_out(check), ignore_errors=True)
        for triple in ("x86_64-linux", "x86_64-windows"):
            host = tempfile.mkdtemp(prefix="m4gate-host-")
            cmd = [recomp, "build", os.path.join(SAMPLES, prog + ".elf"), "--platform", "ps2", "--target", triple,
                   "--out", win_out(check), "--no-package", "--jobs", jobs, "--profile-frames", str(frames),
                   "--host-dir", host]
            t0 = time.time()
            log = os.path.join(RUNS, "winbuild", "%s-%s.log" % (prog, triple))
            with open(log, "w") as lf:
                rc = subprocess.call(cmd, stdout=lf, stderr=subprocess.STDOUT)
            shutil.rmtree(host, ignore_errors=True)
            exists = os.path.exists(win_bin(check, triple))
            print("m4-gate: winbuild %s %s: rc %d (%.0f s)%s" % (prog, triple, rc, time.time() - t0,
                                                               "" if exists else ", NO BINARY"), flush=True)
            ok = ok and rc == 0 and exists
    return ok


def run_ref(cmd, cwd, name, exp):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, timeout=1200)
    with open(os.path.join(exp, name + ".stdout"), "wb") as f:
        f.write(p.stdout)
    with open(os.path.join(exp, name + ".stderr"), "wb") as f:
        f.write(p.stderr)
    return p.returncode


def cmd_winref():
    """Linux reference results, same build, same arguments as check.ps1 (each in a scratch folder)."""
    ok = True
    for check, (prog, frames) in sorted(WIN_PROGS.items()):
        exp = os.path.join(RUNS, "winref", check)
        shutil.rmtree(exp, ignore_errors=True)
        os.makedirs(exp)
        b = win_bin(check, "x86_64-linux")
        if not os.path.exists(b):
            print("m4-gate: winref %s: no Linux binary %s" % (check, b))
            ok = False
            continue
        d = tempfile.mkdtemp(prefix="m4gate-ref-")
        shutil.copy(b, os.path.join(d, prog))
        meta = {"linux_binary_sha256": sha256_file(b)}
        if check == "pad":
            shutil.copy(os.path.join(SAMPLES, "padscript.pad"), d)
            rc = run_ref([os.path.join(d, prog), "--headless", "--frames", str(frames), "--pad-script", "padscript.pad",
                          "--deterministic", "--hash-out", os.path.join(exp, "scripted.hash.json")], d, "scripted", exp)
            same = open(os.path.join(exp, "scripted.stdout"), "rb").read() == \
                open(os.path.join(SAMPLES, "padscript.expected"), "rb").read()
            meta.update(rc=rc, stdout_equals_expected=same)
        elif check == "audio":
            wav = os.path.join(d, "det.wav")
            rc = run_ref([os.path.join(d, prog), "--headless", "--frames", str(frames), "--deterministic",
                          "--audio-wav", wav, "--hash-out", os.path.join(exp, "det.hash.json")], d, "det", exp)
            same = open(os.path.join(exp, "det.stdout"), "rb").read() == \
                open(os.path.join(SAMPLES, "audtone.expected"), "rb").read()
            meta.update(rc=rc, stdout_equals_expected=same, wav_sha256=sha256_file(wav) if os.path.exists(wav) else "missing")
            st = wav_stats(wav) if os.path.exists(wav) else {}
            meta.update(wav_seconds=st.get("seconds"), wav_rms=st.get("rms"))
            m = re.search(r"recomp: audio: [^\n]*", open(os.path.join(exp, "det.stderr"), errors="replace").read())
            meta["audio_line"] = m.group(0) if m else ""
        else:  # memcard: default card folder = <exe dir>/memcard (DECISIONS #58), as on Windows
            for r, want in ((1, "mctest.expected"), (2, "mctest_run2.expected")):
                rc = run_ref([os.path.join(d, prog), "--headless", "--frames", str(frames), "--deterministic",
                              "--hash-out", os.path.join(exp, "run%d.hash.json" % r)], d, "run%d" % r, exp)
                same = open(os.path.join(exp, "run%d.stdout" % r), "rb").read() == open(os.path.join(SAMPLES, want), "rb").read()
                meta.update({"run%d_rc" % r: rc, "run%d_stdout_equals_expected" % r: same})
            tree = card_tree(os.path.join(d, "memcard"))
            meta["card_entries"] = ";".join(tree["entries"])
            for k, v in tree["files"].items():
                meta["card " + k] = v["sha256"]
            rc = meta["run1_rc"] or meta["run2_rc"]
            same = meta["run1_stdout_equals_expected"] and meta["run2_stdout_equals_expected"] and \
                tree["files"].get(CARD_FILES[0], {}).get("sha256") == ICON_SHA and \
                tree["files"].get(CARD_FILES[1], {}).get("sha256") == SAVE_SHA
        shutil.rmtree(d, ignore_errors=True)
        write_kv(os.path.join(exp, "ref.tsv"), meta)
        good = rc == 0 and same and (check != "audio" or "underruns 0," in meta.get("audio_line", "") + ",")
        print("m4-gate: winref %s: %s" % (check, "ok" if good else "FAIL %s" % meta), flush=True)
        ok = ok and good
    return ok


PAD_PS1 = r'''# recomp M4.1 Windows check: scripted and live pad input (padscript.exe, translated). %(build)s
# Run from this folder in the interactive desktop session (synthesized keys reach GetAsyncKeyState
# only in the logged-on user's session, not over SSH / session 0):
#   powershell -ExecutionPolicy Bypass -File .\check.ps1
# The binary reads the keyboard only while its console (or the window owning it, e.g. Windows
# Terminal) is the foreground window (DECISIONS #68), so the live cases first bring this script's
# console to the foreground, and live_unfocused holds a key while a window of this script has the
# focus and requires that the binary does not see it. Do not touch the mouse or keyboard meanwhile.
# Prints one RESULT line per test and M41_WIN_OK / M41_WIN_FAIL at the end.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
Add-Type -Namespace W -Name K -MemberDefinition @'
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("kernel32.dll")] public static extern System.IntPtr GetConsoleWindow();
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern System.IntPtr GetAncestor(System.IntPtr h, uint flags);
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int cmd);
[DllImport("user32.dll")] public static extern bool IsIconic(System.IntPtr h);
'@
Add-Type -AssemblyName System.Windows.Forms
$fail = 0
function Run([string[]]$a, [string]$name) {
    $p = Start-Process .\padscript.exe -ArgumentList $a -NoNewWindow -Wait -PassThru `
         -RedirectStandardOutput "$name.out" -RedirectStandardError "$name.err"
    return $p.ExitCode
}
function Same($a, $b) { (Test-Path $a) -and (Test-Path $b) -and ((Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash) }
function Root([IntPtr]$h) { $r = [W.K]::GetAncestor($h, 3); if ($r -eq [IntPtr]::Zero) { $h } else { $r } }  # GA_ROOTOWNER
# The window that has to be foreground for the binary to read keys: the console window (conhost),
# or the window owning ConPTY's pseudo console window (Windows Terminal).
function ConsoleTop { Root ([W.K]::GetConsoleWindow()) }
# SetForegroundWindow is refused unless the caller may take the foreground; a synthesized Alt
# press (down + up) is the documented way a process that received the last input event gets it.
function Focus([IntPtr]$h) {
    for ($i = 0; $i -lt 5; $i++) {
        [W.K]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero); [W.K]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
        if ([W.K]::IsIconic($h)) { [W.K]::ShowWindow($h, 9) | Out-Null }   # SW_RESTORE, only if minimized
        [W.K]::SetForegroundWindow($h) | Out-Null
        Start-Sleep -Milliseconds 300
        if ((Root ([W.K]::GetForegroundWindow())) -eq (Root $h)) { return $true }
    }
    return $false
}
function LiveCase($c) {
    foreach ($k in $c.keys) { [W.K]::keybd_event([byte]$k, 0, 0, [UIntPtr]::Zero) }
    Start-Sleep -Milliseconds 200
    try { $rc = Run @('--headless','--frames','300') $c.name }
    finally { foreach ($k in $c.keys) { [W.K]::keybd_event([byte]$k, 0, 2, [UIntPtr]::Zero) } }
    $line = (Select-String -Path "$($c.name).out" -Pattern '^start:' | Select-Object -First 1).Line
    if ($rc -eq 0 -and $line -and $line.StartsWith($c.want)) { "RESULT $($c.name) OK" }
    else { "RESULT $($c.name) FAIL exit=$rc got: $line"; $script:fail++ }
}
# 1. scripted input: stdout == the Linux-frozen expected output, hash.json == the Linux run of the same build
$rc = Run @('--headless','--frames','300','--pad-script','padscript.pad','--deterministic','--hash-out','scripted.hash.json') 'scripted'
$okOut = Same 'scripted.out' 'padscript.expected'
$okHash = Same 'scripted.hash.json' 'expected\scripted.hash.json'
if ($rc -eq 0 -and $okOut -and $okHash) { 'RESULT scripted OK (stdout and hash.json == Linux)' } else { "RESULT scripted FAIL exit=$rc stdout=$okOut hash=$okHash"; $fail++ }
# 2-4. live keyboard with the console in the foreground: keys are held down before the binary
# starts and released after it exits
$cases = @(
    @{ name='live_none';  keys=@();            want='start: mode 79 btns 0000 lx 80 ly 80 rx 80 ry 80' },
    @{ name='live_cross'; keys=@(0x5A);        want='start: mode 79 btns 4000 lx 80 ly 80 rx 80 ry 80' },  # Z = cross
    @{ name='live_start_lup'; keys=@(0x0D,0x49); want='start: mode 79 btns 0008 lx 80 ly 00 rx 80 ry 80' }  # Enter = start, I = left stick up
)
$con = ConsoleTop
"INFO console window 0x{0:x} (GetConsoleWindow 0x{1:x}), foreground 0x{2:x}" -f [int64]$con, [int64][W.K]::GetConsoleWindow(), [int64][W.K]::GetForegroundWindow()
if (-not (Focus $con)) { "RESULT live_focus FAIL: could not bring the console window to the foreground (foreground 0x{0:x})" -f [int64][W.K]::GetForegroundWindow(); $fail++ }
else { foreach ($c in $cases) { LiveCase $c } }
# 5. live keyboard while another window has the focus: a form of this script (its own thread, so it
# keeps pumping messages) is brought to the foreground and Z is held; the binary must not see it.
$sync = [hashtable]::Synchronized(@{ hwnd = [IntPtr]::Zero; close = $false })
$rs = [runspacefactory]::CreateRunspace(); $rs.ApartmentState = 'STA'; $rs.ThreadOptions = 'ReuseThread'; $rs.Open()
$rs.SessionStateProxy.SetVariable('sync', $sync)
$ps = [powershell]::Create(); $ps.Runspace = $rs
[void]$ps.AddScript({
    Add-Type -AssemblyName System.Windows.Forms
    $f = New-Object System.Windows.Forms.Form
    $f.Text = 'recomp M4.1 focus test (closes itself)'; $f.TopMost = $true; $f.Width = 480; $f.Height = 120
    $t = New-Object System.Windows.Forms.Timer; $t.Interval = 100
    $t.Add_Tick({ if ($sync.close) { $t.Stop(); $f.Close() } })
    $f.Add_Shown({ $sync.hwnd = $f.Handle; $t.Start() })
    [System.Windows.Forms.Application]::Run($f)
})
$job = $ps.BeginInvoke()
for ($i = 0; $i -lt 50 -and $sync.hwnd -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 100 }
if ($sync.hwnd -eq [IntPtr]::Zero) { 'RESULT live_unfocused FAIL: the focus-test window did not open'; $fail++ }
elseif (-not (Focus $sync.hwnd)) { "RESULT live_unfocused FAIL: could not give the focus-test window the foreground (foreground 0x{0:x})" -f [int64][W.K]::GetForegroundWindow(); $fail++ }
else { LiveCase @{ name='live_unfocused'; keys=@(0x5A); want='start: mode 79 btns 0000 lx 80 ly 80 rx 80 ry 80' } }  # Z held, not seen
$sync.close = $true
try { $ps.EndInvoke($job) | Out-Null } catch { }
$ps.Dispose(); $rs.Close()
Focus $con | Out-Null
# 6. XInput: informational only (a controller cannot be synthesized). Hold A on a connected pad to test by hand.
$x = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -match 'XINPUT|Xbox' }
if ($x) { 'INFO xinput controller present: ' + ($x | Select-Object -First 1).FriendlyName } else { 'INFO no xinput controller present (keyboard path tested)' }
if ($fail -eq 0) { 'M41_WIN_OK' } else { "M41_WIN_FAIL ($fail)"; exit 1 }
'''

AUDIO_PS1 = r'''# recomp M4.2 Windows check: audtone.exe (translated). %(build)s From this folder:
#   powershell -ExecutionPolicy Bypass -File .\check.ps1 [-SkipLive]
# Test 2 plays ~68 s of sound on the default output device (a 220 -> 880 Hz sweep repeating every
# 4 s: 32 s 48 kHz stereo, 32 s 22050 Hz mono, then 4 s 48 kHz stereo at audsrv volume 50, i.e.
# quieter); run it in the interactive desktop session.
param([switch]$SkipLive)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$fail = 0
$wantWav = '%(wav)s'
function Run([string[]]$a, [string]$name) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process .\audtone.exe -ArgumentList $a -NoNewWindow -Wait -PassThru `
         -RedirectStandardOutput "$name.out" -RedirectStandardError "$name.err"
    return @($p.ExitCode, [math]::Round($sw.Elapsed.TotalSeconds, 1))
}
function Same($a, $b) { (Test-Path $a) -and (Test-Path $b) -and ((Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash) }
# 1. deterministic WAV dump: stdout == Linux expected, WAV sha256 and hash.json == Linux, 0 underruns
$r = Run @('--headless','--frames','%(frames)s','--deterministic','--audio-wav','det.wav','--hash-out','det.hash.json') 'det'
$okOut = Same 'det.out' 'audtone.expected'
$okHash = Same 'det.hash.json' 'expected\det.hash.json'
$sha = if (Test-Path det.wav) { (Get-FileHash det.wav -Algorithm SHA256).Hash } else { 'missing' }
$aud = (Select-String -Path det.err -Pattern 'recomp: audio:' | Select-Object -First 1).Line
if ($r[0] -eq 0 -and $okOut -and $okHash -and $sha -eq $wantWav -and ("$aud," -match 'underruns 0,')) { "RESULT deterministic OK ($($r[1]) s; WAV, stdout, hash.json == Linux; $aud)" }
else { "RESULT deterministic FAIL exit=$($r[0]) stdout=$okOut hash=$okHash wav=$sha audio='$aud'"; $fail++ }
# 2. live waveOut output: exit 0, the same stdout, about the 68 s of audio it plays
if (-not $SkipLive) {
    $r = Run @('--headless','--frames','%(frames)s') 'live'
    $okOut = Same 'live.out' 'audtone.expected'
    $aud = (Select-String -Path live.err -Pattern 'audio' | ForEach-Object { $_.Line }) -join ' | '
    if ($r[0] -eq 0 -and $okOut -and $r[1] -ge 60 -and $r[1] -le 100) { "RESULT live OK ($($r[1]) s wall)" }
    else { "RESULT live FAIL exit=$($r[0]) stdout=$okOut wall=$($r[1]) s"; $fail++ }
    "INFO live audio lines: $aud"
    'ASK a person at the machine: was a rising sweep (220 -> 880 Hz, repeating every 4 s) audible for ~68 s: stereo for the first ~32 s, mono for the next ~32 s, then ~4 s stereo again and clearly quieter (audsrv volume 50), with no clicks, stutter or gaps?'
} else { 'INFO live test skipped (-SkipLive)' }
if ($fail -eq 0) { 'M42_WIN_OK' } else { "M42_WIN_FAIL ($fail)"; exit 1 }
'''

MEMCARD_PS1 = r'''# recomp M4.3 Windows check: mctest.exe (translated). %(build)s From this folder:
#   powershell -ExecutionPolicy Bypass -File .\check.ps1
# Runs mctest twice with the default card folder (<exe dir>\memcard, created on demand): run 1 writes
# a save on the empty card, run 2 must read it back. stdout and hash.json == the Linux run of the
# same build, and the host files byte for byte.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
if (Test-Path memcard) { Remove-Item -Recurse -Force memcard }
$fail = 0
function Same($a, $b) { (Test-Path $a) -and (Test-Path $b) -and ((Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash) }
foreach ($r in 1, 2) {
    $p = Start-Process .\mctest.exe -ArgumentList '--headless','--frames','600','--deterministic','--hash-out',"run$r.hash.json" -NoNewWindow -Wait -PassThru `
         -RedirectStandardOutput "run$r.out" -RedirectStandardError "run$r.err"
    $want = if ($r -eq 1) { 'mctest.expected' } else { 'mctest_run2.expected' }
    $okOut = Same "run$r.out" $want
    $okHash = Same "run$r.hash.json" "expected\run$r.hash.json"
    if ($p.ExitCode -eq 0 -and $okOut -and $okHash) { "RESULT run$r OK (stdout and hash.json == Linux)" } else { "RESULT run$r FAIL exit=$($p.ExitCode) stdout=$okOut hash=$okHash"; $fail++ }
}
$files = Get-ChildItem -Recurse -File memcard | ForEach-Object { $_.FullName.Substring((Resolve-Path memcard).Path.Length + 1) } | Sort-Object
$want = @{ 'mc0\RECOMP-MCTEST\icon.sys' = '%(icon)s';
           'mc0\RECOMP-MCTEST\save.dat' = '%(save)s' }
if (($files -join ';') -ne 'mc0\RECOMP-MCTEST\icon.sys;mc0\RECOMP-MCTEST\save.dat') { "RESULT files FAIL: $($files -join ';')"; $fail++ }
else {
    $bad = $want.Keys | Where-Object { (Get-FileHash (Join-Path memcard $_) -Algorithm SHA256).Hash -ne $want[$_] }
    if ($bad) { "RESULT files FAIL sha256: $bad"; $fail++ } else { 'RESULT files OK (exe-relative memcard folder, both sha256 match Linux)' }
}
if ($fail -eq 0) { 'M43_WIN_OK' } else { "M43_WIN_FAIL ($fail)"; 'stderr run1:'; Get-Content run1.err -TotalCount 20; exit 1 }
'''

CHECK_ALL_PS1 = r'''# recomp (Grenadine) M4 Windows checks, all packages of one build (tools/m4-gate.sh --windows-packages).
# %(build)s
# Run on Windows 11 from this folder, in the interactive desktop session (the pad check synthesizes
# key presses; the audio check plays ~68 s of sound and asks a person whether it sounded right):
#   powershell -ExecutionPolicy Bypass -File .\check-all.ps1 [-SkipDoomInterp] [-SkipLive]
# For each package in manifest.tsv: sha256 of the zip == manifest, unpack into run\, run its
# check.ps1, record the verdict. Prints one RECORD line per check (tab-separated, the columns of
# docs/m4-windows.tsv) and M4_WIN_ALL_OK / M4_WIN_ALL_FAIL; writes results-all.txt.
param([switch]$SkipDoomInterp, [switch]$SkipLive)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$rows = Import-Csv -Delimiter "`t" manifest.tsv
$run = Join-Path $PSScriptRoot 'run'
Remove-Item -Recurse -Force $run -ErrorAction SilentlyContinue
New-Item -ItemType Directory $run | Out-Null
$fail = 0
$out = @()
function Say($s) { Write-Host $s; $script:out += $s }
foreach ($r in $rows) {
    $zip = Join-Path $PSScriptRoot $r.zip
    $sha = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
    if ($sha -ne $r.sha256) { Say "RESULT $($r.check) FAIL: $($r.zip) sha256 $sha != manifest $($r.sha256)"; $fail++; continue }
    Expand-Archive -Path $zip -DestinationPath $run -Force
    $script = Join-Path $run "$($r.check)\check.ps1"
    $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $script)
    if ($r.check -eq 'doom' -and $SkipDoomInterp) { $a += '-SkipInterp' }
    if ($r.check -eq 'audio' -and $SkipLive) { $a += '-SkipLive' }
    Say "=== $($r.check) ($($r.zip))"
    # stderr lines of a native command are error records in Windows PowerShell: don't stop on them
    $ErrorActionPreference = 'Continue'
    $lines = @(& powershell.exe @a 2>&1 | ForEach-Object { "$_" })
    $ErrorActionPreference = 'Stop'
    foreach ($l in $lines) { Say "  $l" }
    $verdict = ($lines | Where-Object { $_ -match '^[A-Z0-9]+_WIN_(OK|FAIL)' } | Select-Object -Last 1)
    if (-not $verdict) { $verdict = 'NO_VERDICT' }
    if (-not $verdict.StartsWith($r.token)) { $fail++ }
    $note = ''
    if ($r.check -eq 'doom' -and $SkipDoomInterp) { $note = 'doomdemo --no-translate skipped' }
    if ($r.check -eq 'audio') { $note = if ($SkipLive) { 'live test skipped' } else { 'live: see the ASK line; add an audio-live row if a person approved it' } }
    $out += ("RECORD`t{0}`t{1}`t{2}`t{3}`t{4}`t{5}`t{6}`t{7}`t{8}" -f $r.check, $r.zip, $sha, $r.commit, $r.dirty, $verdict, (Get-Date -Format 'yyyy-MM-dd'), $env:COMPUTERNAME, $note)
}
Write-Host ''
$out | Where-Object { $_ -like 'RECORD*' } | ForEach-Object { Write-Host $_ }
$v = if ($fail -eq 0) { 'M4_WIN_ALL_OK' } else { "M4_WIN_ALL_FAIL ($fail)" }
Say $v
$out | Set-Content -Encoding ascii (Join-Path $PSScriptRoot 'results-all.txt')
if ($fail -ne 0) { exit 1 }
'''


def make_zip(folder_parent, name, zip_path):
    if os.path.exists(zip_path):
        os.remove(zip_path)
    shutil.make_archive(zip_path[:-4], "zip", folder_parent, name)


def sha256sums(folder):
    with open(os.path.join(folder, "SHA256SUMS"), "w") as f:
        for base, _, files in sorted(os.walk(folder)):
            for n in sorted(files):
                if n == "SHA256SUMS":
                    continue
                p = os.path.join(base, n)
                f.write("%s  %s\n" % (sha256_file(p), os.path.relpath(p, folder).replace(os.sep, "/")))


def cmd_winpkg():
    commit, dirty = os.environ.get("M4_COMMIT", "unknown"), os.environ.get("M4_DIRTY", "unknown")
    meta = read_kv(os.path.join(RUNS, "meta.tsv"))
    rsha = meta.get("recomp_sha256", "unknown")
    build = "Built by tools/m4-gate.sh --windows-packages from recomp commit %s (dirty: %s), recomp sha256 %s." % (
        commit, dirty, rsha)
    pk = os.path.join(WINOUT, "pkg")
    shutil.rmtree(pk, ignore_errors=True)
    os.makedirs(pk)
    ok = True
    manifest = []
    for check in ("memcard", "pad", "audio", "doom"):
        d = os.path.join(pk, check)
        if check == "doom":
            src = os.path.join(ROOT, "out", "doom-win")
            readme = open(os.path.join(src, "README.txt"), errors="replace").read() if os.path.exists(src) else ""
            if commit not in readme or rsha not in readme:
                print("m4-gate: winpkg doom: out/doom-win is not from this build (commit %s, recomp %s); "
                      "run the Doom gate with Windows builds (m4-gate.sh --windows-packages without --reuse-doom)" % (commit, rsha))
                ok = False
                continue
            # The GPL-2 text and the source pointer travel with doom.exe (review N6, DECISIONS #68).
            gpl = [n for n in ("DOOM-LICENSE-GPL-2.txt", "SOURCE.txt", "source/tests/elf/doom/doomgeneric_ps2.c")
                   if not os.path.exists(os.path.join(src, n))]
            if gpl:
                print("m4-gate: winpkg doom: out/doom-win lacks %s (doom-gate.py winpkg writes them)" % ", ".join(gpl))
                ok = False
                continue
            shutil.copytree(src, d)
        else:
            prog = WIN_PROGS[check][0]
            exe = win_bin(check, "x86_64-windows")
            refd = os.path.join(RUNS, "winref", check)
            ref = read_kv(os.path.join(refd, "ref.tsv"))
            if not os.path.exists(exe) or not ref:
                print("m4-gate: winpkg %s: missing %s or Linux reference" % (check, exe))
                ok = False
                continue
            os.makedirs(os.path.join(d, "expected"))
            shutil.copy(exe, os.path.join(d, prog + ".exe"))
            if check == "pad":
                files = ["padscript.pad", "padscript.expected"]
                hashes = ["scripted.hash.json"]
                ps1 = PAD_PS1 % {"build": build}
            elif check == "audio":
                files = ["audtone.expected"]
                hashes = ["det.hash.json"]
                ps1 = AUDIO_PS1 % {"build": build, "wav": ref.get("wav_sha256", "").upper(), "frames": WIN_PROGS["audio"][1]}
            else:
                files = ["mctest.expected", "mctest_run2.expected"]
                hashes = ["run1.hash.json", "run2.hash.json"]
                ps1 = MEMCARD_PS1 % {"build": build, "icon": ref.get("card " + CARD_FILES[0], "").upper(),
                                     "save": ref.get("card " + CARD_FILES[1], "").upper()}
            for f in files:
                shutil.copy(os.path.join(SAMPLES, f), d)
            for h in hashes:
                shutil.copy(os.path.join(refd, h), os.path.join(d, "expected", h))
            with open(os.path.join(d, "check.ps1"), "w", newline="\r\n") as f:
                f.write(ps1)
            with open(os.path.join(d, "README.txt"), "w", newline="\r\n") as f:
                f.write("recomp (Grenadine) M4 Windows check '%s' (docs/m4-results.md, DECISIONS #63)\n\n"
                        "Run: powershell -ExecutionPolicy Bypass -File .\\check.ps1   -> %s\n\n%s\n"
                        "%s.elf sha256 %s; Linux reference binary of the same build sha256 %s\n" % (
                            check, WIN_CHECKS[check]["token"], build, prog,
                            sha256_file(os.path.join(SAMPLES, prog + ".elf")), ref.get("linux_binary_sha256")))
            sha256sums(d)
        z = os.path.join(pk, check + ".zip")
        make_zip(pk, check, z)
        manifest.append((check, check + ".zip", sha256_file(z), commit, dirty, WIN_CHECKS[check]["token"], rsha))
        print("m4-gate: package %s: %s sha256 %s" % (check, z, manifest[-1][2]), flush=True)
    # combined: the four zips + manifest + check-all.ps1
    allname = "m4-win"
    alld = os.path.join(pk, allname)
    os.makedirs(alld)
    with open(os.path.join(alld, "manifest.tsv"), "w", newline="\r\n") as f:
        f.write("check\tzip\tsha256\tcommit\tdirty\ttoken\trecomp_sha256\n")
        for m in manifest:
            f.write("\t".join(m) + "\n")
    for m in manifest:
        shutil.copy(os.path.join(pk, m[1]), alld)
    with open(os.path.join(alld, "check-all.ps1"), "w", newline="\r\n") as f:
        f.write(CHECK_ALL_PS1 % {"build": build})
    with open(os.path.join(alld, "README.txt"), "w", newline="\r\n") as f:
        f.write("recomp (Grenadine) M4 Windows checks, one build (docs/m4-results.md, DECISIONS #63)\n\n"
                "Run: powershell -ExecutionPolicy Bypass -File .\\check-all.ps1   -> M4_WIN_ALL_OK / M4_WIN_ALL_FAIL\n"
                "Copy the RECORD lines it prints into docs/m4-windows.tsv (drop the word RECORD).\n\n%s\n" % build)
    zall = os.path.join(pk, allname + ".zip")
    make_zip(pk, allname, zall)
    # publish: out/m4-win/<check>.zip, m4-win.zip, manifest.tsv, SHA256SUMS
    for n in os.listdir(WINOUT):
        if n != "pkg":
            p = os.path.join(WINOUT, n)
            shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
    for m in manifest:
        shutil.copy(os.path.join(pk, m[1]), WINOUT)
    shutil.copy(zall, WINOUT)
    shutil.copy(os.path.join(alld, "manifest.tsv"), WINOUT)
    with open(os.path.join(WINOUT, "SHA256SUMS"), "w") as f:
        for n in sorted(os.listdir(WINOUT)):
            if n.endswith(".zip"):
                f.write("%s  %s\n" % (sha256_file(os.path.join(WINOUT, n)), n))
    shutil.rmtree(pk, ignore_errors=True)
    print("m4-gate: combined package %s sha256 %s" % (os.path.join(WINOUT, allname + ".zip"),
                                                    sha256_file(os.path.join(WINOUT, allname + ".zip"))))
    return ok and len(manifest) == 4


# ------------------------------------------------------------------ summary (host)
class Rows:
    def __init__(self):
        self.rows = []

    def add(self, item, check, ok, detail, kind="linux"):
        res = ok if isinstance(ok, str) else ("PASS" if ok else "FAIL")
        self.rows.append({"item": item, "check": check, "result": res, "detail": detail, "kind": kind})


def git(*a):
    try:
        p = subprocess.run(["git", "-C", ROOT] + list(a), capture_output=True, text=True, timeout=120)
        return p.returncode, p.stdout
    except (OSError, subprocess.SubprocessError):
        return 1, ""


def short(s, n=16):
    return (s or "-")[:n]


def parse_check_log(path):
    """The log tools/m4-gate.sh writes around `make check` (M4GATE-CHECK header/trailer lines)."""
    info = {"path": path, "tests": {}}
    try:
        text = open(path, errors="replace").read()
    except OSError:
        info["error"] = "cannot read %s" % path
        return info
    for l in text.splitlines():
        m = re.match(r"M4GATE-CHECK (\S+) (.*)$", l)
        if m:
            info[m.group(1)] = m.group(2).strip()
        m = re.match(r"\s*\d+/(\d+) Test +#\d+: (\S+) \.+\s*(\S+)", l)
        if m:
            info["tests"][m.group(2)] = m.group(3)
            info["ctest_total"] = int(m.group(1))
        m = re.match(r"(\d+)% tests passed, (\d+) tests failed out of (\d+)", l)
        if m:
            info["ctest_line"] = l.strip()
            info["ctest_failed"], info["ctest_of"] = int(m.group(2)), int(m.group(3))
    lines = [l.strip() for l in text.splitlines()]
    for tok in ("RECOMP_CHECK_OK", "SSIM_TEST_OK", "LEGAL_OK"):
        info[tok] = tok in lines
    return info


def check_rows(R, a, meta, head, dirty):
    log = parse_check_log(a["check_log"])
    prov_ok = log.get("commit") == head and log.get("recomp_sha256") == meta.get("recomp_sha256") and \
        log.get("recomp_check_sha256") == meta.get("recomp_check_sha256") and \
        (dirty != "no" or log.get("dirty") == "no")
    R.add("1", "make check provenance == this gate (HEAD, dirty, recomp sha256 of linux-release and linux-check)", prov_ok,
          "log %s: commit %s, dirty %s, recomp %s, check %s%s" % (
              os.path.relpath(a["check_log"], ROOT), short(log.get("commit"), 12), log.get("dirty"),
              short(log.get("recomp_sha256")), short(log.get("recomp_check_sha256")),
              "" if a["check_reused"] == "0" else " (reused with --check-log)"))
    ok = log.get("exit") == "0" and log["RECOMP_CHECK_OK"] and log.get("ctest_failed") == 0
    R.add("1", "make check -> RECOMP_CHECK_OK", ok, "%s; %s; SSIM_TEST_OK %s, LEGAL_OK %s, exit %s, %s" % (
        "RECOMP_CHECK_OK" if log["RECOMP_CHECK_OK"] else "no RECOMP_CHECK_OK line", log.get("ctest_line", "no ctest line"),
        log["SSIM_TEST_OK"], log["LEGAL_OK"], log.get("exit"), log.get("seconds", "?") + " s"))
    sub = parse_check_log(a["ctest_log"]) if a["check_reused"] != "0" else None
    for t in M4_TESTS:
        st = log["tests"].get(t)
        good = st == "Passed"
        det = "make check: %s" % st
        if sub is not None:
            st2 = sub["tests"].get(t)
            good = good and st2 == "Passed"
            det += "; gate re-run (ctest -R): %s" % st2
        R.add("1", "ctest %s" % t, good, det)
    return log


def srow(row, need_cov=False):
    if not row:
        return False, "no samples row"
    ok = bool(row.get("pass")) and bool(row.get("deterministic")) and row.get("expected") is True
    det = "pass %s, deterministic %s (%s frame records), stdout == .expected %s, exits %s, final state %s" % (
        row.get("pass"), row.get("deterministic"), row.get("frame_records"), row.get("expected"),
        " ".join(str(x) for x in row.get("exits") or []), short(row.get("state_sha256")))
    if need_cov:
        cov = row.get("coverage")
        ok = ok and cov is not None and cov >= COVERAGE_MIN
        det += ", coverage %s" % ("%.2f%%" % (cov * 100) if cov is not None else "-")
    return ok, det


def pad_rows(R, f):
    ps = f.get("pad_script", {})
    for m in ("interp", "translated"):
        ok, det = srow(ps.get(m, {}).get(("padscript", m)), m == "translated")
        R.add("2", "M4.1 padscript (own, libpad) %s: stdout == script-derived .expected, 2 runs" % m, ok, det)
    sg = f.get("samples_gate", {})
    for s, what in (("pad", "ps2sdk rpc/pad, PADMAN old protocol"), ("padx", "ps2sdk rpc/padx, XPADMAN")):
        ok, det = srow(sg.get((s, "interp")))
        R.add("2", "M4.1 %s (%s) samples gate row, 3 runs" % (s, what), ok, det)
    n = sum(1 for r in sg.values() if r.get("pass"))
    fl = f.get("samples_floor")
    R.add("2", "samples gate >= FLOOR", fl is not None and n >= fl and n == len(sg),
          "%d/%d pass, FLOOR %s" % (n, len(sg), fl))
    a = ps.get("interp", {}).get(("padscript", "interp")) or {}
    b = ps.get("translated", {}).get(("padscript", "translated")) or {}
    ok = bool(a.get("deterministic")) and bool(b.get("deterministic")) and a.get("state_sha256") and \
        a.get("state_sha256") == b.get("state_sha256")
    R.add("2", "M4.1 script determinism", ok,
          "padscript.pad sha256 %s is state-hash item PAD1 of every frame record; hash.json identical across "
          "runs in each mode (%s records); final state interp %s == translated %s" % (
              short(f.get("pad_file_sha256")), a.get("frame_records"), short(a.get("state_sha256")),
              short(b.get("state_sha256"))))


def audio_rows(R, f):
    au = f.get("audio", {})
    for p in ("audtone", "playwav", "playwav2"):
        for m in ("interp", "translated"):
            ok, det = srow(au.get((p, m)), m == "translated")
            R.add("3", "M4.2 %s %s samples row (2 runs)" % (p, m), ok, det)
        ents = [f["wavs"].get("%s/%s/run%d" % (p, m, r), {}) for m in ("interp", "translated") for r in (1, 2)]
        shas = set(e.get("sha256") for e in ents)
        rms = [float(e.get("rms", 0)) for e in ents]
        secs = [float(e.get("seconds", 0)) for e in ents]
        unders = [bool(e.get("audio_line")) and re.search(r", underruns 0(,|$)", e["audio_line"]) is not None for e in ents]
        ok = all(e.get("exists") for e in ents) and len(shas) == 1 and None not in shas and min(rms) > RMS_MIN and all(unders)
        if p == "audtone":
            ok = ok and min(secs) >= AUDTONE_MIN_S
        R.add("3", "M4.2 %s WAV: one sha256 over 2 runs x 2 modes, RMS > %.2f, underruns 0%s" % (
            p, RMS_MIN, ", >= 60 s" if p == "audtone" else ""), ok,
            "sha256 %s (%d distinct over %d dumps), %.3f s, rms %.4f, underruns 0 in %d/4 runs; %s" % (
                short(sorted(x for x in shas if x)[0] if any(shas) else None, 64), len(shas), len(ents), min(secs), min(rms),
                sum(unders), (ents[0].get("audio_line") or "no audio line").replace("|", "/")))


def memcard_rows(R, f):
    mc = f.get("memcard", {})
    for p, m, what in (("mctest", "interp", "XMCSERV"), ("mctest", "translated", "XMCSERV"),
                       ("mctestold", "interp", "old MCSERV")):
        ok, det = srow(mc.get(m, {}).get((p, m)), m == "translated")
        R.add("4", "M4.3 %s (%s) %s: write/list/read back byte-exact on a fresh card, 2 runs" % (p, what, m), ok, det)
    ok, det = srow(f.get("samples_gate", {}).get(("mc_example", "interp")))
    R.add("4", "M4.3 mc_example (ps2sdk rpc/memorycard) samples gate row", ok, det)
    for m in ("interp", "translated"):
        p = f.get("mc_persistence", {}).get(m, {})
        r1, r2 = p.get("run1", {}), p.get("run2", {})
        files = p.get("card", {}).get("files", {})
        want = {CARD_FILES[0]: ICON_SHA, CARD_FILES[1]: SAVE_SHA}
        okf = sorted(files) == CARD_FILES and all(files[k]["sha256"] == v for k, v in want.items())
        ok = r1.get("rc") == 0 and r2.get("rc") == 0 and r1.get("stdout_equal") and r2.get("stdout_equal") and okf
        R.add("4", "M4.3 persistence %s (gate re-run): run 1 == mctest.expected, run 2 reads the save back == "
              "mctest_run2.expected, host files sha256" % m, ok,
              "rc %s/%s, stdout %s/%s; %s" % (r1.get("rc"), r2.get("rc"), r1.get("stdout_equal"), r2.get("stdout_equal"),
                                               ", ".join("%s %d B %s" % (k, v["size"], short(v["sha256"])) for k, v in sorted(files.items()))))
        e = f.get("memcard_e2e_card", {}).get(m, {}).get("files", {})
        oke = sorted(e) == CARD_FILES and all(e[k]["sha256"] == v for k, v in want.items())
        R.add("4", "M4.3 e2e_memcard_%s card folder on the host" % m, oke,
              ", ".join("%s %s" % (k, short(v["sha256"])) for k, v in sorted(e.items())) or "empty")


# The rows of tools/doom-gate.py's summary that only a full run has (P0: --no-native, P4: --no-oracle).
DOOM_REQUIRED_ROWS = ("P0 native build == doomdemo.expected (ASLR off, 2 runs)",
                      "P0 native frames that vary under ASLR are native-unstable rows",
                      "P4 Play! == PS2 reference")


def doom_rows(R, a, meta, head, dirty):
    path = os.path.join(DOOM_RUNS, "summary.md")
    try:
        text = open(path, errors="replace").read()
    except OSError:
        R.add("5", "Doom gate summary", False, "no runs/doom-gate/summary.md")
        return {}
    m = re.search(r"sha256 `([0-9a-f]{64})`", text)
    dsha = m.group(1) if m else None
    m = re.search(r"commit `([0-9a-f]{40})`, dirty: ([^\n]*)", text)
    dcommit, ddirty = (m.group(1), m.group(2).strip()) if m else (None, None)
    strict = "strict-state on" in text
    prov = dcommit == head and dsha == meta.get("recomp_sha256") and (dirty != "no" or ddirty == "no")
    R.add("5", "Doom gate provenance == this gate (HEAD, dirty, recomp sha256)", prov,
          "commit %s, dirty %s, recomp %s%s" % (short(dcommit, 12), ddirty, short(dsha),
                                                 "" if a["doom_reused"] == "0" else " (reused with --reuse-doom)"))
    lines = text.rstrip().splitlines()
    verdict = lines[-1].strip() if lines else ""
    R.add("5", "tools/doom-gate.sh (default: strict state) -> DOOM_GATE_OK", verdict == "DOOM_GATE_OK" and strict and
          a.get("doom_rc") in ("0", None, ""), "%s; %s; doom-gate.sh exit %s" % (
              verdict, "strict-state on" if strict else "strict-state OFF", a.get("doom_rc")))
    table = {}
    for l in lines:
        mm = re.match(r"\| (P\d[^|]*|doom[^|]*) \| (PASS|FAIL|INFO) \| (.*) \|$", l)
        if mm:
            table[mm.group(1).strip()] = mm.group(2)
            R.add("5", "doom-gate: " + mm.group(1).strip(), mm.group(2) if mm.group(2) == "INFO" else mm.group(2) == "PASS",
                  mm.group(3).strip())
    # A complete Doom gate (review S2, DECISIONS #68): doom-gate.sh's --no-oracle, --no-native and
    # --skip-build each leave out a step whose rows are then INFO or missing, and INFO rows decide
    # nothing, so --reuse-doom must not accept such a summary. Required: the options line of a full
    # run and the P0 / P4 rows present and PASS.
    om = re.search(r"^- options: (.*)$", text, re.M)
    opts = [x.strip() for x in om.group(1).split(",")] if om else []
    need_opts = ["strict-state on", "oracle run/cached", "native re-run", "build fresh"]
    need_rows = list(DOOM_REQUIRED_ROWS)
    miss = [o for o in need_opts if o not in opts] + ["row '%s' %s" % (r, table.get(r, "missing")) for r in need_rows
                                                       if table.get(r) != "PASS"]
    R.add("5", "Doom gate ran in full: Play! (P4) and the native rebuild (P0) run and PASS, fresh builds, strict state",
          not miss, "options: %s%s" % (", ".join(opts) or "none", "" if not miss else "; NOT A GATE RUN: " + "; ".join(miss)))
    return {"commit": dcommit}


def det_rows(R, f):
    def st(rows, p, m):
        return (rows.get((p, m)) or {}).get("state_sha256")
    pairs = {
        "padscript": (st(f["pad_script"].get("interp", {}), "padscript", "interp"),
                      st(f["pad_script"].get("translated", {}), "padscript", "translated"), "e2e_pad_script_{interp,translated}"),
        "mctest": (st(f["memcard"].get("interp", {}), "mctest", "interp"),
                   st(f["memcard"].get("translated", {}), "mctest", "translated"), "e2e_memcard_{interp,translated}"),
    }
    for p in ("audtone", "playwav", "playwav2"):
        pairs[p] = (st(f["audio"], p, "interp"), st(f["audio"], p, "translated"), "e2e_audio")
    cm = f.get("clockmodes", {})
    pairs["clockmodes"] = ((cm.get("interp") or {}).get("state_sha256"), (cm.get("translated") or {}).get("state_sha256"),
                           "e2e_clock_modes (one build; hash.json equal apart from \"mode\": %s)" % cm.get("body_equal"))
    for p in ("doomdemo", "doom"):
        a = read_kv(os.path.join(DOOM_RUNS, "%s-interp" % p, "run.tsv")).get("final_state_sha256")
        b = read_kv(os.path.join(DOOM_RUNS, "%s-translated" % p, "run.tsv")).get("final_state_sha256")
        pairs[p] = (a, b, "doom gate runs/doom-gate/%s-{interp,translated}" % p)
    for p in DET_PROGRAMS:
        a, b, src = pairs[p]
        ok = bool(a) and a == b and (p != "clockmodes" or cm.get("body_equal") is True)
        R.add("6", "interp == translated final state: %s" % p, ok, "%s / %s (%s)" % (short(a), short(b), src))


def windows_rows(R, head):
    """docs/m4-windows.tsv: the last row per check counts (DECISIONS #63)."""
    rec = {}
    try:
        with open(RECORD) as fh:
            hdr = None
            for l in fh:
                if not l.strip() or l.startswith("#"):
                    continue
                cols = l.rstrip("\n").split("\t")
                if hdr is None:
                    hdr = cols
                    continue
                r = dict(zip(hdr, cols + [""] * (len(hdr) - len(cols))))
                rec[r["check"]] = r
    except OSError:
        pass
    _, abi_head = git("show", "HEAD:runtime/include/recomp/abi.h")
    abi = lambda t: (re.search(r"kAbiVersion = (\d+)", t) or [None, "?"])[1]
    man = read_kv_table(os.path.join(WINOUT, "manifest.tsv"))
    status = {}
    for check, spec in WIN_CHECKS.items():
        r = rec.get(check)
        if not r:
            R.add("7", "Windows %s" % check, "MISSING", "no row in docs/m4-windows.tsv", "windows")
            status[check] = "MISSING"
            continue
        c = r.get("commit", "")
        rc, full = git("rev-parse", "--verify", "-q", c + "^{commit}") if c else (1, "")
        full = full.strip()
        notes = []
        if rc != 0:
            state = "STALE"
            notes.append("commit %s unknown" % c)
        else:
            anc = git("merge-base", "--is-ancestor", full, "HEAD")[0] == 0
            _, changed = git("diff", "--name-only", full, "HEAD", "--", *spec["scope"])
            changed = [x for x in changed.splitlines() if x]
            _, abi_then = git("show", "%s:runtime/include/recomp/abi.h" % full)
            if not anc:
                state = "STALE"
                notes.append("commit %s is not an ancestor of HEAD" % full[:12])
            elif changed:
                _, commits = git("log", "--format=%h", "%s..HEAD" % full, "--", *spec["scope"])
                state = "STALE"
                notes.append("built at %s; %d product/input paths changed since (commits %s)%s" % (
                    full[:7], len(changed), " ".join(commits.split()),
                    "; runtime ABI %s -> %s" % (abi(abi_then), abi(abi_head)) if abi(abi_then) != abi(abi_head) else ""))
            else:
                state = "CURRENT"
                notes.append("built at %s; no product/input change since%s" % (
                    full[:7], " (HEAD)" if full == head else ""))
            if r.get("dirty", "") != "no":
                if check == "audio-live":
                    notes.append("dirty flag %s not used: a by-ear approval carries while its scope is unchanged" % (
                        r.get("dirty") or "unknown"))
                else:
                    notes.append("package built from a dirty or untraced tree (dirty: %s)" % (r.get("dirty") or "unknown"))
                    if state == "CURRENT":
                        state = "STALE"
        res = r.get("result", "")
        if res == spec["token"]:
            verdict = "OK"
        elif res.lower().startswith("pending") or not res:
            verdict = "PENDING"
        elif "FAIL" in res:
            verdict = "FAIL"
        else:
            verdict = "UNCLEAR"
        m = man.get(check)
        if m and m.get("commit") == r.get("commit"):
            notes.append("package sha256 %s local out/m4-win/%s" % (
                "==" if m.get("sha256") == r.get("package_sha256") else "!=", m.get("zip")))
        final = "OK" if (verdict == "OK" and state == "CURRENT") else (
            "FAIL" if verdict == "FAIL" else ("PENDING" if verdict == "PENDING" else "STALE" if verdict == "OK" else verdict))
        status[check] = final
        R.add("7", "Windows %s (%s)" % (check, r.get("package", "")), final,
              "recorded %s on %s by %s; package sha256 %s; %s; %s" % (
                  res or "-", r.get("date") or "-", r.get("who") or "-", short(r.get("package_sha256"), 64), "; ".join(notes),
                  r.get("note") or ""), "windows")
    return status


def read_kv_table(path):
    out = {}
    try:
        with open(path) as fh:
            hdr = fh.readline().rstrip("\r\n").split("\t")
            for l in fh:
                cols = l.rstrip("\r\n").split("\t")
                if len(cols) >= 2:
                    d = dict(zip(hdr, cols))
                    out[d["check"]] = d
    except OSError:
        pass
    return out


def cmd_summary(argv):
    a = dict(x.split("=", 1) for x in argv)
    run = read_kv(os.path.join(RUNS, "run.tsv"))
    a.update({k: v for k, v in run.items() if k not in a})
    meta = read_kv(os.path.join(RUNS, "meta.tsv"))
    f = load_json(os.path.join(RUNS, "facts.json")) or {}
    # JSON keys of samples rows were tuples: rebuild from the "sample/mode" pairs
    for k in ("samples_gate", "audio"):
        f[k] = fix_keys(f.get(k))
    for k in ("pad_script", "memcard"):
        f[k] = {m: fix_keys(v) for m, v in (f.get(k) or {}).items()}
    f.setdefault("wavs", {})
    _, head = git("rev-parse", "HEAD")
    head = head.strip()
    _, st = git("status", "--porcelain", "--ignore-submodules=dirty")
    dirty_now = "yes (%d paths)" % len(st.splitlines()) if st.strip() else "no"
    dirty = a.get("dirty", dirty_now)
    R = Rows()
    clean = dirty == "no" and dirty_now == "no" and head == a.get("commit")
    R.add("0", "checkout clean and unchanged during the run",
          "NOT GATING" if (not clean and a.get("allow_dirty") == "1" and head == a.get("commit")) else clean,
          "HEAD %s at start %s; dirty at start: %s, at end: %s%s" % (
              head[:12], a.get("commit", "?")[:12], dirty, dirty_now,
              " (--allow-dirty: the verdict is FAIL whatever the other rows say)" if a.get("allow_dirty") == "1" else ""),
          "linux" if clean or a.get("allow_dirty") != "1" else "meta")
    check_rows(R, a, meta, head, dirty)
    if f:
        pad_rows(R, f)
        audio_rows(R, f)
        memcard_rows(R, f)
    else:
        R.add("2-4", "facts (runs/m4-gate/facts.json)", False, "missing: the collect step did not run")
    if a.get("doom") == "skipped":
        R.add("5", "Doom gate", False, "skipped (--no-doom): not a gate run")
    else:
        doom_rows(R, a, meta, head, dirty)
    if f:
        det_rows(R, f)
    wst = windows_rows(R, head)
    legal = open(os.path.join(RUNS, "legal.log"), errors="replace").read() if os.path.exists(os.path.join(RUNS, "legal.log")) else ""
    R.add("8", "tools/legal-scan.sh on the tree -> LEGAL_OK", "LEGAL_OK" in legal.split(), legal.strip().splitlines()[-1] if legal.strip() else "no output")
    linux = [r for r in R.rows if r["kind"] == "linux" and r["result"] != "INFO"]  # doom-gate INFO rows decide nothing
    lin_fail = [r for r in linux if r["result"] != "PASS"]
    win_ok = all(v == "OK" for v in wst.values())
    gating = dirty == "no" and dirty_now == "no" and head == a.get("commit")
    linux_v = "M4_LINUX_OK" if not lin_fail else "M4_LINUX_FAIL"
    reasons = []
    if lin_fail:
        reasons.append("%d Linux rows not PASS" % len(lin_fail))
    if not win_ok:
        reasons.append("Windows rows not current+OK: %s" % ", ".join("%s %s" % (k, v) for k, v in wst.items() if v != "OK"))
    if not gating:
        reasons.append("dirty checkout (--allow-dirty): not gating")
    verdict = "M4_GATE_OK" if not reasons else "M4_GATE_FAIL"
    # outputs
    tsv = os.path.join(RUNS, "summary.tsv")
    md = os.path.join(RUNS, "summary.md")
    for p in (tsv, md):
        if os.path.exists(p):
            os.remove(p)
    with open(tsv, "w") as fo:
        fo.write("item\tcheck\tresult\tdetail\n")
        for r in R.rows:
            fo.write("%s\t%s\t%s\t%s\n" % (r["item"], r["check"], r["result"], r["detail"].replace("\t", " ")))
    hdr = ["# M4 gate (tools/m4-gate.sh, DECISIONS #63)", "",
           "- checkout: commit `%s`, dirty: %s%s" % (head, dirty, "" if gating else " -> **not gating**"),
           "- recomp: `%s` sha256 `%s`; ctest's `%s` sha256 `%s`" % (
               meta.get("recomp_path", "").replace(ROOT, "/work"), meta.get("recomp_sha256"),
               meta.get("recomp_check_path", "").replace(ROOT, "/work"), meta.get("recomp_check_sha256")),
           "- run: %s, BUILD_DIR %s, options: %s" % (a.get("started", "?"), a.get("build_dir", "?"), a.get("options") or "none"),
           "- Linux rows: %d, %d not PASS; Windows checks: %s" % (
               len(linux), len(lin_fail), ", ".join("%s %s" % (k, v) for k, v in wst.items())), ""]
    body = ["| item | check | result | detail |", "|---|---|---|---|"]
    for r in R.rows:
        body.append("| %s | %s | %s | %s |" % (r["item"], r["check"].replace("|", "/"), r["result"],
                                             r["detail"].replace("|", "/")))
    tail = ["", linux_v] + (["", "Not OK: " + "; ".join(reasons)] if reasons else []) + ["", verdict]
    with open(md, "w") as fo:
        fo.write("\n".join(hdr + body + tail) + "\n")
    if a.get("write_doc", "1") == "1":
        if os.path.exists(RESULTS_DOC):
            os.remove(RESULTS_DOC)
        with open(RESULTS_DOC, "w") as fo:
            fo.write("# M4 gate results\n\nWritten by `tools/m4-gate.sh` (copy of runs/m4-gate/summary.md). How the rows are "
                     "decided: DECISIONS #63; Windows results: docs/m4-windows.tsv.\n\n")
            fo.write("\n".join(hdr[2:] + body + tail) + "\n")
    print("\n".join(hdr + body + tail))
    return verdict == "M4_GATE_OK"


def fix_keys(d):
    if not d:
        return {}
    out = {}
    for k, v in d.items():
        if isinstance(k, str) and "/" in k:
            s, m = k.split("/", 1)
            out[(s, m)] = v
        else:
            out[k] = v
    return out


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    cmd, rest = argv[0], argv[1:]
    fns = {"meta": cmd_meta, "collect": cmd_collect, "winbuild": cmd_winbuild, "winref": cmd_winref, "winpkg": cmd_winpkg}
    if cmd in fns:
        return 0 if fns[cmd]() else 1
    if cmd == "summary":
        return 0 if cmd_summary(rest) else 1
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
