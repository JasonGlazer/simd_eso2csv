"""Benchmark simd_eso2csv thread scaling, AVX2 vs scalar scanning, with and without writing the CSV.

usage: python bench.py path\\to\\simd_eso2csv.exe path\\to\\file.eso [runs]
"""
import os
import re
import statistics
import subprocess
import sys
import tempfile

exe, eso = sys.argv[1], sys.argv[2]
runs = int(sys.argv[3]) if len(sys.argv) > 3 else 7
out = os.path.join(tempfile.gettempdir(), "simd_eso2csv_bench.csv")
size_mb = os.path.getsize(eso) / 1e6


def run(args):
    r = subprocess.run([exe, eso, out] + args, capture_output=True, text=True, check=True)
    return float(re.search(r"total ([\d.]+)s", r.stderr).group(1))


for write in (False, True):
    label = "parse + write CSV" if write else "parse only (no write)"
    for scalar in (False, True):
        for t in (1, 2, 4, 6, 8, 12, 16, 24):
            args = ([] if write else ["--no-write"]) + (["--scalar"] if scalar else []) + ["--threads", str(t)]
            run(args)  # warm-up
            xs = [run(args) for _ in range(runs)]
            m = statistics.median(xs)
            print(f"{label:22s} {'scalar' if scalar else 'avx2':6s} threads={t:2d}  "
                  f"median {m:6.3f}s  min {min(xs):6.3f}s  {size_mb / m:6.0f} MB/s", flush=True)
