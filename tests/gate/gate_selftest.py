#!/usr/bin/env python3
"""Offline self-test of the gate scripts (review S2 and N8, DECISIONS #68). Python 3 stdlib, no
build, no guest runs: ctest `gate_selftest` (CMakeLists.txt) runs it in every `make check`.

S2: `tools/m4-gate.sh --reuse-doom` imports runs/doom-gate/summary.md through m4-gate.py's
doom_rows. A summary in which Play! (P4) or the native rebuild (P0) did not run, or that was made
with --skip-build or without strict state, or that names another commit or recomp binary, must
give at least one FAIL row (which makes M4_LINUX_FAIL). The summaries are written by doom-gate.py's
own writer (write_summary with p0_rows / p4_row), as doom-gate.sh's --no-oracle / --no-native /
--skip-build runs write them, plus hand-edited variants of a full one (the review's negative test).
A full run's summary is the positive control: every row PASS.

N8: every Windows check's staleness scope contains the scripts that generate its check.ps1.
"""
import importlib.util
import os
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, os.path.join(ROOT, path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


M4 = load("m4gate", "tools/m4-gate.py")
DG = load("doomgate", "tools/doom-gate.py")

COMMIT = "0123456789abcdef0123456789abcdef01234567"
OTHER_COMMIT = "fedcba9876543210fedcba9876543210fedcba98"
SHA = "a" * 64
OTHER_SHA = "b" * 64
DG_LINES = ["DGFRAME 1 gametic 1 crc 0x00000001", "DGEND frames 1 gametic 1"]


class Gate:
    """One doom-gate.py summary in a scratch runs/doom-gate, read back by m4-gate.py."""

    def __init__(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.runs = self.tmp.name
        DG.RUNS = self.runs
        M4.DOOM_RUNS = self.runs

    def write(self, native=True, oracle=True, strict=True, skip_build=False, commit=COMMIT, sha=SHA):
        c = DG.Checks()
        c.add("P3 committed references consistent", True, "test")
        nlog = os.path.join(self.runs, "native.log")
        if native:
            with open(nlog, "w") as f:
                f.write("address-dependent frames under ASLR: \nDOOM_NATIVE_OK\n")
        elif os.path.exists(nlog):
            os.remove(nlog)
        ran = DG.p0_rows(c, nlog, {})
        odg = os.path.join(self.runs, "dg.txt")
        with open(odg, "w") as f:
            f.write("\n".join(DG_LINES) + "\n")
        DG.p4_row(c, not oracle, odg, DG_LINES)
        c.add("P5 doomdemo interp == translated", True, "test")
        meta = {"recomp": "/work/build/tN/linux-release/recomp", "recomp_sha256": sha, "commit": commit, "dirty": "no"}
        stdout = sys.stdout
        sys.stdout = open(os.devnull, "w")  # write_summary prints the summary
        try:
            DG.write_summary(c, meta, strict, not oracle, {}, ran, skip_build)
        finally:
            sys.stdout.close()
            sys.stdout = stdout
        return c

    def text(self):
        return open(os.path.join(self.runs, "summary.md")).read()

    def edit(self, text):
        with open(os.path.join(self.runs, "summary.md"), "w") as f:
            f.write(text)

    def rows(self, head=COMMIT, sha=SHA):
        R = M4.Rows()
        M4.doom_rows(R, {"doom_reused": "1", "doom_rc": ""}, {"recomp_sha256": sha}, head, "no")
        return R.rows

    def close(self):
        self.tmp.cleanup()


def failing(rows):
    return [r for r in rows if r["kind"] == "linux" and r["result"] not in ("PASS", "INFO")]


class ReuseDoom(unittest.TestCase):
    def setUp(self):
        self.g = Gate()

    def tearDown(self):
        self.g.close()

    def assertRejected(self, rows, why):
        self.assertTrue(failing(rows), "%s: m4-gate accepted it:\n%s" % (why, "\n".join(
            "%s %s %s" % (r["result"], r["check"], r["detail"]) for r in rows)))

    def test_full_run_is_accepted(self):
        c = self.g.write()
        self.assertTrue(c.ok())
        self.assertIn("- options: strict-state on, oracle run/cached, native re-run, build fresh", self.g.text())
        rows = self.g.rows()
        self.assertEqual(failing(rows), [])
        self.assertTrue(any(r["check"].startswith("Doom gate ran in full") and r["result"] == "PASS" for r in rows))

    def test_no_oracle_p4_is_info_not_pass(self):
        c = self.g.write(oracle=False)
        p4 = [r for r in c.rows if r[0].startswith("P4")]
        self.assertEqual([r[1] for r in p4], ["INFO"])
        self.assertTrue(c.ok())  # doom-gate itself still prints DOOM_GATE_OK for a diagnosis run
        self.assertTrue(self.g.text().rstrip().endswith("DOOM_GATE_OK"))
        self.assertRejected(self.g.rows(), "--no-oracle summary")

    def test_no_native_rejected(self):
        self.g.write(native=False)
        self.assertIn("native not re-run (--no-native)", self.g.text())
        self.assertRejected(self.g.rows(), "--no-native summary")

    def test_no_oracle_and_no_native_rejected(self):
        self.g.write(native=False, oracle=False)
        self.assertRejected(self.g.rows(), "--no-oracle --no-native summary")

    def test_skip_build_rejected(self):
        self.g.write(skip_build=True)
        self.assertIn("build skipped (--skip-build)", self.g.text())
        self.assertRejected(self.g.rows(), "--skip-build summary")

    def test_strict_state_off_rejected(self):
        self.g.write(strict=False)
        self.assertRejected(self.g.rows(), "--no-strict-state summary")

    def test_review_negative_test(self):
        # The review's edit of a full summary (docs/m4-review.md S2): options "oracle skipped", the
        # P0 rows deleted, P4 replaced by the old --no-oracle PASS text.
        self.g.write()
        t = self.g.text().replace("oracle run/cached", "oracle skipped")
        t = "\n".join(l for l in t.splitlines() if not l.startswith("| P0 "))
        t = "\n".join("| P4 Play! == PS2 reference | PASS | not run (--no-oracle); the committed reference is Play!'s |"
                      if l.startswith("| P4 ") else l for l in t.splitlines()) + "\n"
        self.g.edit(t)
        self.assertRejected(self.g.rows(), "review's hand-edited summary")
        # ... and each edit on its own.
        self.g.write()
        self.g.edit("\n".join(l for l in self.g.text().splitlines() if not l.startswith("| P0 ")) + "\n")
        self.assertRejected(self.g.rows(), "P0 rows deleted")
        self.g.write()
        self.g.edit("\n".join(l for l in self.g.text().splitlines() if not l.startswith("| P4 ")) + "\n")
        self.assertRejected(self.g.rows(), "P4 row deleted")
        self.g.write()
        self.g.edit("\n".join(l for l in self.g.text().splitlines() if not l.startswith("- options:")) + "\n")
        self.assertRejected(self.g.rows(), "options line deleted")

    def test_old_options_line_rejected(self):
        # A summary of the doom-gate before #68 (no native/build fields) does not count.
        self.g.write()
        self.g.edit(self.g.text().replace(", native re-run, build fresh", ""))
        self.assertRejected(self.g.rows(), "pre-#68 options line")

    def test_other_commit_rejected(self):
        self.g.write(commit=OTHER_COMMIT)
        self.assertRejected(self.g.rows(), "summary of another commit")

    def test_other_recomp_rejected(self):
        self.g.write(sha=OTHER_SHA)
        self.assertRejected(self.g.rows(), "summary of another recomp binary")
        self.g.write()
        self.assertRejected(self.g.rows(sha=OTHER_SHA), "this gate's recomp differs from the summary's")

    def test_missing_summary_rejected(self):
        self.assertRejected(self.g.rows(), "no summary")


class WindowsScope(unittest.TestCase):
    def test_generators_in_scope(self):
        for check, spec in M4.WIN_CHECKS.items():
            for gen in M4.WIN_GENERATORS[check]:
                self.assertIn(gen, spec["scope"], "%s: %s generates its check script" % (check, gen))
        self.assertIn("tools/doom-gate.py", M4.WIN_CHECKS["doom"]["scope"])
        for check in ("pad", "audio", "memcard", "doom"):
            self.assertIn("tools/m4-gate.py", M4.WIN_CHECKS[check]["scope"])


if __name__ == "__main__":
    r = unittest.main(argv=[sys.argv[0], "-v"], exit=False, warnings="ignore").result
    ok = r.wasSuccessful() and r.testsRun > 0
    print("GATE_SELFTEST_OK" if ok else "GATE_SELFTEST_FAIL")
    sys.exit(0 if ok else 1)
