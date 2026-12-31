# Four-way benchmark snapshot (2027-01-01)

This records the eight-case benchmark for NeoCore commit `e230866`,
measured in one session as the interpreter and with the [JIT](Jit.md), against Lua 5.5
and the C++ reference. All eight checksums matched in every process of every round. The
summary table in [ReadMe.md](../ReadMe.md#performance-test-results) is derived from this
record, and [Benchmarking.md](Benchmarking.md) describes the method.

## Method

- Session 2026-12-31 16:11:52-16:12:55 UTC. One warmup round followed by five measured rounds;
  each round runs the executables serially in an order rotated by one position.
  Runner: a copy of `Tools/bench/measure.py` that can pass `--jit on` to a console,
  run with `--rounds 5 --neoscript none` and pinned to the performance cores.
- Each process reports the best of five in-process repetitions per case; the tables
  show the median of those per-round values and the per-round range.
- The NeoCore console is a CMake Release build without IPO and runs without debug
  metadata (`neocore --file bench.nc`). The JIT column runs the same executable and
  script with `--jit on`. Compilation happens while the script loads and is outside the
  timed region. Lua runs `bench.lua`; the C++ executable is `bench_cpp.exe`.
- No other build or test ran during the session.

## Environment

```text
CPU       : Intel Core i7-12700F (12C/20T)      RAM : 64 GB
OS        : Windows 11 Pro 64-bit (build 26300)
NeoCore   : CMake Release, MSVC 19.51 /O2 /Ob2 /MT, static CRT, no IPO
Lua       : Lua 5.5.0 (official Win64 binary)
C++       : MSVC 19.51 /O2 /std:c++17 (x64)
```

## Executables and sources

| Name | File | Dispatch offset | SHA-256 (prefix) |
| --- | --- | ---: | --- |
| NeoCore, NeoCore JIT | `neocore.exe` (CMake Release) | 39 | `62a77b6449ea1ea0` |
| Lua | `lua55.exe` | | `0d20768e1b2b438f` |
| C++ | `Samples/bench/bench_cpp.exe` | | `71d3f8717d76477e` |

"Dispatch offset" is the position, within a 64-byte line, of the first instruction of
the dispatch sequence in the benchmark's `RunInternal` instantiation
(`Tools/bench/dispatch_offset.py`). This build sits at offset 39, read by hand because
the script does not recognize the register used in this build. Compiled code does not
use this loop.

| Source | SHA-256 (prefix) |
| --- | --- |
| `bench.nc` | `df9a45bf473000ee` |
| `bench.lua` | `7fdc9d39636cacad` |

## Medians (ms)

| Case | NeoCore | NeoCore JIT | Lua | C++ | Checksum |
| --- | ---: | ---: | ---: | ---: | ---: |
| loop_sum | 133 | 23 | 198 | 13.0 | 12497500 |
| float_math | 152 | 85 | 317 | 59.4 | 21666 |
| func_call | 77 | 15 | 159 | 4.4 | 12502500 |
| fib_recursive | 76 | 39 | 92 | 7.0 | 2178309 |
| array_rw | 29 | 10 | 48 | 2.5 | 25493856 |
| map_str | 34 | 16 | 42 | 61.9 | 90000 |
| string_ops | 34 | 26 | 146 | 13.9 | 438890 |
| particles | 42 | 7 | 50 | 3.6 | 10461222 |
| Sum of case medians | 577 | 221 | 1052 | 165.7 | |

## Per-round range (ms)

| Case | NeoCore | NeoCore JIT | Lua | C++ |
| --- | ---: | ---: | ---: | ---: |
| loop_sum | 133-135 | 22-24 | 196-199 | 12.7-13.2 |
| float_math | 150-155 | 83-85 | 310-334 | 58.0-60.6 |
| func_call | 77-78 | 15-15 | 159-163 | 4.3-4.5 |
| fib_recursive | 75-77 | 39-39 | 90-93 | 6.9-7.1 |
| array_rw | 29-29 | 10-11 | 47-48 | 2.4-2.6 |
| map_str | 33-35 | 16-16 | 40-43 | 61.0-62.9 |
| string_ops | 33-35 | 26-27 | 145-149 | 13.6-14.0 |
| particles | 41-43 | 7-7 | 50-52 | 3.5-3.6 |

## Observations

- The interpreter is faster than Lua in all eight cases with separated ranges; the sum
  of case medians is 0.55x Lua.
- The JIT is faster than the interpreter in all eight cases with separated ranges; its
  sum is 0.38x the interpreter and 0.21x Lua.
- The JIT sum is 1.33x the C++ reference. Without `map_str`, where the C++ reference is
  slow, it is 1.98x.

## What this comparison cannot isolate

- Code placement: shifting only the dispatch loop has moved single cases by up to
  about 25%, so differences between NeoCore builds are attributed to source changes
  only when the ranges separate at equal dispatch offsets.
- Results from other sessions are not comparable with these numbers: between the
  previous record and this one the unchanged Lua and C++ binaries moved by about
  2-3% in the sum. No earlier NeoCore build was timed in this session. Earlier
  snapshots of this file are in the repository history.
- The C++ reference is a ceiling, not a peer; its `map_str` case uses
  `std::unordered_map<std::string, int>` and is slower than the scripts, which hash
  interned keys once.
- Lua is a separate binary with its own build settings.
