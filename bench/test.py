"""Regression test: simd_eso2csv output must be byte-identical to the saved ReadVarsESO output in testdata/.

Each testdata/<name>.xz input has a matching testdata/<name>.ref.csv.xz, produced by
`ReadVarsESO <name>.rvi unlimited` (EnergyPlus 26.2). Files are decompressed to a temp folder with
Python's lzma module, so no xz tool is needed.

usage: python test.py path\\to\\simd_eso2csv.exe [name ...]
       (default: every .eso/.mtr in testdata/)
"""
import filecmp
import glob
import lzma
import os
import shutil
import subprocess
import sys
import tempfile

exe = os.path.abspath(sys.argv[1])
here = os.path.dirname(os.path.abspath(__file__))
data = os.path.join(here, "..", "testdata")
names = sys.argv[2:] or sorted(
    os.path.basename(p)[:-3] for p in glob.glob(os.path.join(data, "*.xz")) if not p.endswith(".ref.csv.xz")
)


def unxz(src, dst):
    with lzma.open(src, "rb") as fi, open(dst, "wb") as fo:
        shutil.copyfileobj(fi, fo, 1 << 22)


ok = True
work = tempfile.mkdtemp(prefix="simd_eso2csv_test_")
try:
    for name in names:
        inp = os.path.join(work, name)
        ref = os.path.join(work, name + ".ref.csv")
        unxz(os.path.join(data, name + ".xz"), inp)
        unxz(os.path.join(data, name + ".ref.csv.xz"), ref)
        # 1 thread, default (4 threads, ReadFile input), 24 threads (memory-mapped input), scalar scanner
        for opt in (["--threads", "1"], [], ["--threads", "24"], ["--scalar"]):
            got = os.path.join(work, "got.csv")
            subprocess.run([exe, inp, got] + opt, capture_output=True, check=True)
            same = filecmp.cmp(ref, got, shallow=False)
            ok &= same
            print(f"{name} {' '.join(opt) or '(default)'}: {'identical' if same else 'DIFFERENT'}", flush=True)
        os.remove(inp)
        os.remove(ref)
    # Missing input (from EnergyPlus PR #11598's TestReadVarsMissingESO): nonzero exit plus a message naming it
    r = subprocess.run([exe, os.path.join(work, "missing.eso"), os.path.join(work, "report.csv")], capture_output=True, text=True)
    same = r.returncode != 0 and "missing.eso" in r.stderr and not os.path.exists(os.path.join(work, "report.csv"))
    ok &= same
    print(f"missing.eso: {'nonzero exit with message' if same else 'WRONG: rc=%d stderr=%r' % (r.returncode, r.stderr)}")
finally:
    shutil.rmtree(work, ignore_errors=True)
print("PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
