#!/usr/bin/env python3
"""Re-measure the pass corpus's Rust twins on a new rustc against an old one (ADR 0067 R6).

A `tests/logos/pass` fixture is a Rust twin when it compiles as Rust once its `package` /
`use` lines are dropped (a `fn main() -> i32` is wrapped so its value is the exit code).
Each twin is built and run by both compilers, and the record says, per twin, whether the
new release gives the same exit code and stdout as the old one.

    scripts/rust_twin_drift.py --old RUSTC_OLD --new RUSTC_NEW [--jobs N] [--manifest FILE]

The manifest is the record of the re-measurement: a fixture's comment that cites the old
release keeps its date and its release (it is true as written), and the manifest says
which of those claims were re-run on the new one with the same result, and whether each
fixture's .expected states the new release's run (a `no` there is also where Logos differs
from Rust by design, e.g. a panic aborts: exit 134 / 132, rustc 101; DIVERGENCES A7).
Exit 1 when some twin drifted between the releases (the drifted twins are printed).
"""
import argparse, datetime, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PASS = os.path.join(REPO, "tests", "logos", "pass")
DROP = re.compile(r"^\s*(package|use)\s[^;]*;\s*(//.*)?$")
MAIN_I32 = re.compile(r"^fn main\(\)\s*->\s*i32\s*\{", re.M)
WRAP = ("\nfn main() { let c = logos_main(); { use std::io::Write; let _ = std::io::stdout().flush(); }"
        " std::process::exit(c) }\n")


def twin(src):
    s = "\n".join(l for l in src.split("\n") if not DROP.match(l))
    if MAIN_I32.search(s):
        s = MAIN_I32.sub("fn logos_main() -> i32 {", s, count=1) + WRAP
    return s


def run(rustc, d, tag, src):
    p, exe = os.path.join(d, tag + ".rs"), os.path.join(d, tag)
    open(p, "w").write(src)
    try:
        c = subprocess.run([rustc, "--edition", "2024", "-A", "warnings", "-C", "opt-level=0", "-o", exe, p],
                           capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return None
    if c.returncode != 0:
        return None
    try:
        r = subprocess.run([exe], capture_output=True, timeout=20)
    except subprocess.TimeoutExpired:
        return ("TIMEOUT", b"")
    return (r.returncode, r.stdout)


def expected_agrees(base, got):
    """Does the fixture's .expected state the run `got` gives? Only the keyed form
    (`exit: N` and an optional `stdout:` body) is compared; another form is "-"."""
    p = os.path.join(PASS, base + ".expected")
    if got is None or not os.path.exists(p):
        return "-"
    want = open(p, encoding="utf-8", errors="replace").read()
    m = re.match(r"exit: (-?\d+)\n(?:stdout:\n(.*))?\Z", want, re.S)
    if not m:
        return "-"
    rc, out = got
    if str(rc) != m.group(1):
        return "no"
    if m.group(2) is None:
        return "yes"
    return "yes" if m.group(2).rstrip("\n") == out.decode("utf-8", "replace").rstrip("\n") else "no"


def version(rustc):
    return subprocess.run([rustc, "--version"], capture_output=True, text=True).stdout.strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--old", required=True)
    ap.add_argument("--new", required=True)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 8)
    ap.add_argument("--manifest")
    a = ap.parse_args()
    bases = sorted(f[:-6] for f in os.listdir(PASS) if f.endswith(".logos"))

    def one(base):
        src = open(os.path.join(PASS, base + ".logos"), encoding="utf-8", errors="replace").read()
        t = twin(src)
        with tempfile.TemporaryDirectory() as d:
            o = run(a.old, d, "old", t)
            if o is None:
                return base, None
            n = run(a.new, d, "new", t)
        verdict = "same" if n == o else "refused" if n is None else "differs"
        return base, (verdict, expected_agrees(base, n))

    with ThreadPoolExecutor(a.jobs) as ex:
        res = dict(ex.map(one, bases))
    twins = {b: v for b, v in res.items() if v is not None}
    drift = {b: v for b, v in twins.items() if v[0] != "same"}
    disagree = sorted(b for b, v in twins.items() if v[1] == "no")
    vo, vn = version(a.old), version(a.new)
    print(f"fixtures {len(bases)}; twins (compile under {vo}) {len(twins)}; drift under {vn} {len(drift)}")
    for b, v in sorted(drift.items()):
        print(f"  {b}: {v[0]}, .expected agrees with the new release: {v[1]}")
    print(f".expected disagrees with the new release: {len(disagree)}")
    for b in disagree:
        print(f"  {b}")
    if a.manifest:
        with open(a.manifest, "w") as f:
            f.write(f"# Rust twins of tests/logos/pass re-measured: written by scripts/rust_twin_drift.py, "
                    f"{datetime.date.today().isoformat()}.\n"
                    f"# old: {vo}\n# new: {vn}\n"
                    f"# A line per fixture that compiles as Rust under the old release (--edition 2024):\n"
                    f"#   same    = the new release gives the same exit code and stdout\n"
                    f"#   differs = it gives another; refused = it does not compile the twin\n"
                    f"# second column: the fixture's keyed .expected (exit + stdout) states the new release's run\n"
                    f"#   (yes / no; - when the .expected is in another form)\n"
                    f"# fixtures {len(bases)}, twins {len(twins)}, drift {len(drift)}, .expected disagrees {len(disagree)}\n")
            for b in sorted(twins):
                f.write(f"{b}\t{twins[b][0]}\t{twins[b][1]}\n")
    return 1 if drift else 0


if __name__ == "__main__":
    sys.exit(main())
