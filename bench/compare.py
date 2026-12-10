"""Time ReadVarsESO against simd_eso2csv on every test file in testdata/ and print a Markdown table.

Each case runs `runs` times per tool; the table reports the mean wall-clock time, including process
start-up, measured the same way for both tools. Both tools also have their output checked against the
saved reference CSV.

usage: python compare.py path\\to\\simd_eso2csv.exe path\\to\\ReadVarsESO.exe [runs] [threads]
"""
import filecmp
import glob
import lzma
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

exe = os.path.abspath(sys.argv[1])
readvars = os.path.abspath(sys.argv[2])
runs = int(sys.argv[3]) if len(sys.argv) > 3 else 3
threads = sys.argv[4] if len(sys.argv) > 4 else "4"
data = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "testdata")
names = sorted(os.path.basename(p)[:-3] for p in glob.glob(os.path.join(data, "*.xz")) if not p.endswith(".ref.csv.xz"))


def unxz(src, dst):
    with lzma.open(src, "rb") as fi, open(dst, "wb") as fo:
        shutil.copyfileobj(fi, fo, 1 << 22)


def timed(cmd, cwd):
    t = time.perf_counter()
    subprocess.run(cmd, cwd=cwd, capture_output=True, check=True)
    return time.perf_counter() - t


rows = []
work = tempfile.mkdtemp(prefix="simd_eso2csv_compare_")
try:
    for name in names:
        inp, ref = os.path.join(work, name), os.path.join(work, "ref.csv")
        unxz(os.path.join(data, name + ".xz"), inp)
        unxz(os.path.join(data, name + ".ref.csv.xz"), ref)
        rv_out, se_out = os.path.join(work, "rv.csv"), os.path.join(work, "se.csv")
        with open(os.path.join(work, "t.rvi"), "w") as f:
            f.write(f"{inp}\n{rv_out}\n0\n")
        rv = [timed([readvars, "t.rvi", "unlimited"], work) for _ in range(runs)]
        se = [timed([exe, inp, se_out, "--threads", threads], work) for _ in range(runs)]
        ok = filecmp.cmp(ref, rv_out, shallow=False) and filecmp.cmp(ref, se_out, shallow=False)
        mb = os.path.getsize(inp) / 1e6
        rows.append((name, mb, statistics.mean(rv), statistics.mean(se), ok))
        print(f"{name}: {mb:.2f} MB  ReadVarsESO {rv}  simd_eso2csv {se}  outputs match reference: {ok}", flush=True)
        os.remove(inp)
finally:
    shutil.rmtree(work, ignore_errors=True)


def fmt(s):
    return f"{s:.2f} s" if s >= 1 else f"{s * 1000:.0f} ms"


print()
print(f"| Test file | ESO/MTR size | ReadVarsESO | simd_eso2csv ({threads} threads) | Speedup |")
print("|---|---|---|---|---|")
for name, mb, rv, se, ok in rows:
    size = f"{mb:.1f} MB" if mb >= 1 else f"{mb * 1000:.0f} KB"
    x = rv / se
    print(f"| `{name}` | {size} | {fmt(rv)} | {fmt(se)} | {x:.0f}× |" if x >= 10 else f"| `{name}` | {size} | {fmt(rv)} | {fmt(se)} | {x:.1f}× |")
