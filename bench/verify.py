"""Check simd_eso2csv output is byte-identical to ReadVarsESO (unlimited columns) for each ESO/MTR given.

usage: python verify.py path\\to\\simd_eso2csv.exe path\\to\\ReadVarsESO.exe file1.eso [file2.mtr ...]
"""
import filecmp
import os
import subprocess
import sys
import tempfile

exe, readvars, files = sys.argv[1], sys.argv[2], sys.argv[3:]
ok = True
for f in files:
    f = os.path.abspath(f)
    work = tempfile.mkdtemp(prefix="simd_eso2csv_verify_")
    ref = os.path.join(work, "ref.csv")
    with open(os.path.join(work, "t.rvi"), "w") as rvi:
        rvi.write(f"{f}\n{ref}\n0\n")
    subprocess.run([readvars, "t.rvi", "unlimited"], cwd=work, capture_output=True, check=True)
    for opt in (["--threads", "1"], [], ["--scalar"]):
        got = os.path.join(work, "got.csv")
        subprocess.run([exe, f, got] + opt, capture_output=True, check=True)
        same = filecmp.cmp(ref, got, shallow=False)
        ok &= same
        print(f"{os.path.basename(f)} {' '.join(opt) or '(all threads)'}: {'identical' if same else 'DIFFERENT'}")
sys.exit(0 if ok else 1)
