# simd_eso2csv

A prototype, fast replacement for EnergyPlus's `ReadVarsESO`. It converts an `.eso` or `.mtr` file to CSV, and its output is byte-for-byte identical to `ReadVarsESO <file>.rvi unlimited`.

## How it works

- Memory-maps the input file.
- Parses the data dictionary serially; it is small.
- Splits the body into chunks. Each chunk starts at a line where ReadVarsESO would begin a new row: an environment line, or a row-starting timestamp whose time differs from the previous one.
- Scans each chunk for `,` and `\n`, 64 bytes at a time, using AVX2 compare/movemask bitmasks. This is the same idea as simdjson's "stage 1".
- Copies values as raw bytes and never converts them to `double`.
- Pivots each chunk from long form (one value per line) to wide form (one row per timestamp). A thread pool processes the chunks, and the main thread writes them out in order.

## Build

```powershell
cmake -S . -B build
cmake --build build --config Release
```

Or, with Visual Studio 2022 and no CMake, run `build.bat`.

The tool needs Windows and a CPU with AVX2.

## Usage

```
simd_eso2csv in.eso out.csv [--threads N] [--scalar] [--no-write]
```

- `--threads N`: number of worker threads. The default is all hardware threads.
- `--scalar`: scan byte by byte instead of with AVX2, for comparison.
- `--no-write`: parse and build the CSV in memory without writing it, to time the parser alone.

## ReadVarsESO compatibility

The output matches these ReadVarsESO behaviours:

- the header has `Key:Variable [Units](Frequency)` columns in dictionary order;
- the Date/Time column uses the format ` MM/DD  HH:MM:SS`, ` MM/DD`, `January`, and so on;
- each row starts at the most frequent timestamp type present, and values reported less often are merged into the current row;
- an hourly timestamp that repeats the last timestep's time is merged into that row;
- trailing empty columns are left off, and rows with no values are skipped;
- each line ends with `" \r\n"`.

Not implemented yet:

- `.rvi`/`.mvi` variable selection;
- the default 255-column limit (output always behaves like `unlimited`);
- Detailed/Each Call frequencies (not tested);
- Linux/macOS memory-mapping.

## Results (prototype, December 2026)

Test input: an annual run of `RefBldgMediumOfficeNew2004_Chicago` on EnergyPlus 26.2, with extra output variables at timestep, hourly, daily and monthly frequency. The ESO is 526 MB, with 24 M lines and 788 columns; the CSV is 396 MB. The machine was a Ryzen 9 3900X (12 cores, 24 threads), with a warm file cache.

| | Time |
|---|---|
| ReadVarsESO | 371 s |
| simd_eso2csv, 1 thread | 1.04 s |
| simd_eso2csv, 4–12 threads | 0.25 s |

Times for parsing only, without writing the CSV:

| Threads | 1 | 2 | 4 | 8 | 12 | 24 |
|---|---|---|---|---|---|---|
| AVX2 | 0.62 s | 0.32 s | 0.21 s | 0.15 s | 0.134 s | 0.158 s |
| Scalar | 0.80 s | 0.41 s | 0.25 s | 0.17 s | 0.145 s | 0.152 s |

- Multiple threads give most of the speedup.
- When the CSV is written, gains stop at about 4 threads. The limit is the single writer thread, which writes to the OS file cache at about 1.6 GB/s.
- AVX2 scanning is about 25–30% faster on one thread, and makes no difference from 8 threads up. ESO lines are short, so building the output rows costs more than finding the delimiters.

## Tests and scripts

`testdata/` holds xz-compressed test ESO/MTR files with their saved ReadVarsESO output. `testdata/README.md` describes how they were made.

- `bench/test.py` is the regression test. It decompresses each test file, runs it in 1-thread, all-thread and scalar modes, and requires output identical to the saved reference. No EnergyPlus install is needed:

  ```powershell
  python bench\test.py build\simd_eso2csv.exe
  ```

- `bench/verify.py` checks that the output is identical to ReadVarsESO's on the files you give it. It runs ReadVarsESO live.
- `bench/bench.py` measures thread scaling (decompress `testdata/bigout.eso.xz` first), AVX2 versus scalar scanning, and timing with and without writing the CSV.
