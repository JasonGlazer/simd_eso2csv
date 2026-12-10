# simd_eso2csv

A prototype, fast replacement for EnergyPlus's `ReadVarsESO`. It converts an `.eso` or `.mtr` file to CSV, and its output is byte-for-byte identical to `ReadVarsESO <file>.rvi unlimited`.

## How it works

- Parses the data dictionary serially, from a memory map of the input; it is small.
- Splits the body into chunks of about 2 MB. Each chunk starts at a line where ReadVarsESO would begin a new row: an environment line, or a row-starting timestamp whose time differs from the previous one.
- Each worker thread gets its chunk's bytes in one of two ways:
  - with 4 or fewer threads, `ReadFile` into a reused buffer;
  - with more threads, the shared memory map.
- Scans each chunk for `,` and `\n`, 64 bytes at a time, using AVX2 compare/movemask bitmasks. This is the same idea as simdjson's "stage 1".
- Copies values as raw bytes and never converts them to `double`. Each value is copied with one fixed 32-byte AVX2 load/store.
- Pivots each chunk from long form (one value per line) to wide form (one row per timestamp). Each row walks only the columns that have values, in sorted order, rather than every column.
- Formats timestamps without heap allocation.
- Recycles output buffers between chunks, so they stay mapped and warm in cache.
- Writes with a single in-order writer using `WriteFile`. Workers may run at most `threads + 2` chunks ahead of it.

## Build

```powershell
cmake -S . -B build
cmake --build build --config Release
```

Or, with Visual Studio 2022 and no CMake, run `build.bat`.

The tool needs Windows and a CPU with AVX2.

## Usage

```
simd_eso2csv in.eso out.csv [--threads N] [--scalar] [--no-write] [--input=read|map]
```

- `--threads N`: number of worker threads. The default is `min(4, hardware threads)`. With the CSV written, the single writer thread is the bottleneck (about 2 GB/s into the OS file cache), and 3–4 parser threads keep it busy. More threads only compete with it.
- `--scalar`: scan byte by byte instead of with AVX2, for comparison.
- `--no-write`: parse and build the CSV in memory without writing it, to time the parser alone.
- `--input=read|map`: force `ReadFile` or memory-mapped chunk input. By default it uses `read` for 4 or fewer threads and `map` above that.

## ReadVarsESO compatibility

The output matches these ReadVarsESO behaviours:

- the header has `Key:Variable [Units](Frequency)` columns in dictionary order;
- the Date/Time column uses the format ` MM/DD  HH:MM:SS`, ` MM/DD`, `January`, and so on;
- each row starts at the most frequent timestamp type present, and values reported less often are merged into the current row;
- an hourly timestamp that repeats the last timestep's time is merged into that row;
- trailing empty columns are left off, and rows with no values are skipped;
- each line ends with `" \r\n"`.

A missing input file gives a nonzero exit code and an error message.

Not implemented yet:

- `.rvi`/`.mvi` variable selection;
- the default 255-column limit (output always behaves like `unlimited`);
- Detailed/Each Call frequencies (not tested);
- Linux/macOS file I/O.

## Which ReadVarsESO to compare against

The ReadVarsESO shipped with EnergyPlus 25.2, 26.1 and 26.2 is about **2.3× slower** than the one in 25.1. The test file was `testdata/hourly.eso` (69 MB):

| ReadVarsESO build | Time | Toolchain found in the exe |
|---|---|---|
| E+ 25.1 | 18.1 s | MinGW gcc 8.1, `msvcrt.dll` |
| E+ 25.2 / 26.1 / 26.2 | 40.8–41.2 s | MinGW-w64 gcc 14.2, UCRT (`api-ms-win-crt-*`) |
| `src/ReadVars/ReadVarsESO.f90` built locally, gfortran 8.3, `-O0` | 17.2 s | |
| same, `-O2` | 16.8 s | |
| same, `-O3 -march=native` | 16.9 s | |

All builds produce byte-identical CSVs. The difference comes from the gcc 14.2/UCRT toolchain and runtime, not from the optimization level: `-O0` versus `-O2` changes little for this I/O-bound program.

EnergyPlus PR [#11598](https://github.com/NatLabRockies/EnergyPlus/pull/11598) shows the same pattern (E+ 25.1 at 0.149 s versus E+ 26.1 at 0.335 s on its benchmark).

There is a separate EnergyPlus build issue. When EnergyPlus is built with MSVC plus MinGW gfortran, `cmake/CMakeAddFortranSubdirectory/config_mingw.cmake.in` does not pass `CMAKE_BUILD_TYPE` to the Fortran sub-build. ReadVarsESO is therefore compiled with only `-cpp -ffree-line-length-275`, which is `-O0`.

The results below use the faster **E+ 25.1** ReadVarsESO as the baseline.

## Results (December 2026)

Test input: an annual run of `RefBldgMediumOfficeNew2004_Chicago` on EnergyPlus 26.2, with extra output variables at timestep, hourly, daily and monthly frequency. The ESO is 526 MB, with 24 M lines and 788 columns; the CSV is 396 MB. The machine was a Ryzen 9 3900X (12 cores, 24 threads), with a warm file cache. Figures are medians.

| | Time | vs ReadVarsESO 25.1 |
|---|---|---|
| ReadVarsESO, E+ 25.1 | 96.9 s | 1× |
| ReadVarsESO, E+ 26.2 | 371 s | 0.26× |
| simd_eso2csv, 1 thread | 0.67 s | ~145× |
| simd_eso2csv, default (4 threads) | 0.27 s | ~360× |

### Every test case: ReadVarsESO 25.1 vs simd_eso2csv (4 threads)

Each case was run 3 times per tool, and the table gives the mean wall-clock time. Both tools' outputs matched the saved reference CSV on every run. Times include process start-up, measured the same way for both tools with `bench/compare.py`.

| Test file | ESO/MTR size | ReadVarsESO 25.1 | simd_eso2csv (4 threads) | Speedup |
|---|---|---|---|---|
| `bigout.eso` | 526.0 MB | 95.45 s | 0.49 s | 196× |
| `hourly.eso` | 69.4 MB | 18.62 s | 0.27 s | 69× |
| `bigout.mtr` | 3.8 MB | 1.80 s | 0.28 s | 6.4× |
| `lowfreq.eso` | 844 KB | 0.30 s | 0.20 s | 1.5× |
| `1ZoneUncontrolled.eso` | 143 KB | 0.29 s | 0.44 s* | 0.6×* |
| `monthly.eso` | 46 KB | 0.26 s | 0.20 s | 1.3× |
| `1ZoneUncontrolled.mtr` | 5 KB | 0.25 s | 0.23 s | 1.1× |
| `meteronly.mtr` | 5 KB | 0.25 s | 0.19 s | 1.3× |

On this machine, launching any process takes about 0.19–0.24 s. Even `cmd /c exit` averages 192 ms, most likely because security software checks each launch. That fixed cost dominates every file under a few MB for both tools, so those speedups mostly compare start-up times.

\* The `1ZoneUncontrolled.eso` mean includes one 0.92 s first run, apparently that launch-time check. The other two runs took 0.21 s and 0.20 s, which is 1.4× faster than ReadVarsESO.

simd_eso2csv's own reported time for `bigout.eso` is about 0.27 s; the remaining ~0.2 s is process start-up and exit.

Effect of the second optimization round (alternating runs of the old and new builds, 9 each):

| Threads | 1 | 2 | 4 | 8 | 12 | 24 |
|---|---|---|---|---|---|---|
| Parse only, before | 0.625 s | 0.359 s | 0.224 s | 0.177 s | 0.182 s | 0.207 s |
| Parse only, after | 0.472 s | 0.298 s | 0.168 s | 0.170 s | 0.170 s | 0.179 s |
| With write, before | 1.107 s | 0.424 s | 0.309 s | 0.323 s | 0.273 s | 0.316 s |
| With write, after | 0.673 s | 0.355 s | 0.272 s | 0.290 s | 0.273 s | 0.277 s |

- **Single thread is 1.64× faster with the CSV written.** The gains come from:
  - reusing a hot ~2 MB output buffer, instead of zero-filling and faulting in one 470 MB `std::string`;
  - reading input with `ReadFile` instead of page-faulting the memory map (about 0.07 s versus 0.12 s per 526 MB);
  - walking only the filled columns in each row;
  - fixed 32-byte value copies;
  - timestamps formatted without allocation.
- **With several threads, the CSV write sets the limit.** Writing 396 MB into the Windows file cache takes about 0.16–0.20 s however it is done. I tried one thread versus parallel positional `WriteFile`, and a memory-mapped output file with parallel copies. A memory-mapped output was prototyped in the converter and was no faster, so it was removed.
- AVX2 scanning is about 25–30% faster than scalar on one thread, and makes little difference at 8+ threads.

## Tests and scripts

`testdata/` holds xz-compressed test ESO/MTR files with their saved ReadVarsESO output. `testdata/README.md` describes how they were made. It includes the scenarios from EnergyPlus PR #11598's `test_readvars.py`:

- the `1ZoneUncontrolled` design-day ESO and MTR;
- a meter-only (`OutputControl:Files,No,Yes,No`) MTR;
- a missing input file.

Scripts:

- `bench/test.py` is the regression test. It needs no EnergyPlus install:

  ```powershell
  python bench\test.py build\simd_eso2csv.exe
  ```

  For each test file, it requires output identical to the saved reference in four modes: 1 thread, the default, 24 threads (memory-mapped input), and scalar scanning. It also checks that a missing input file fails cleanly.
- `bench/verify.py` checks that the output is identical to ReadVarsESO's on the files you give it. It runs ReadVarsESO live.
- `bench/compare.py` times ReadVarsESO against simd_eso2csv on every test file. It runs each case N times (default 3), checks both outputs against the reference, and prints the Markdown table above:

  ```powershell
  python bench\compare.py build\simd_eso2csv.exe C:\EnergyPlusV25-1-0\PostProcess\ReadVarsESO.exe 3 4
  ```

- `bench/bench.py` measures thread scaling (decompress `testdata/bigout.eso.xz` first), AVX2 versus scalar scanning, and timing with and without writing the CSV.

## License

BSD 3-Clause. See [LICENSE](LICENSE).

The test data in `testdata/` was generated by running example and test models that ship with [EnergyPlus](https://github.com/NatLabRockies/EnergyPlus), which is distributed under its own BSD-style license.
