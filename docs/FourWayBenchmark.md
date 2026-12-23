# Four-way benchmark snapshot (2026-12-24)

This records the eight-case benchmark for NeoCore commit `e4fe479`,
measured in one session against the NeoScript console, Lua 5.5 and
the C++ reference. All eight checksums matched in every process of every round. The
summary table in [ReadMe.md](../ReadMe.md#performance-test-results) is derived from this
record, and [Benchmarking.md](Benchmarking.md) describes the method.

## Method

- Session 2026-12-23 15:55:40-15:57:37 UTC. One warmup round followed by five measured rounds;
  each round runs the executables serially in an order rotated by one position.
  Runner: `Tools/bench/measure.py --rounds 5 --label fix-20261224`.
- Each process reports the best of five in-process repetitions per case; the tables
  show the median of those per-round values and the per-round range.
- The NeoCore console is a CMake Release build without IPO and runs without debug
  metadata (`neocore --file bench.nc`). NeoScript runs its own `bench.ns`; Lua runs
  `bench.lua`; the C++ executable is `bench_cpp.exe`.
- No other build or test ran during the session.

## Environment

```text
CPU       : Intel Core i7-12700F (12C/20T)      RAM : 64 GB
OS        : Windows 11 Pro 64-bit (build 26300)
NeoCore   : CMake Release, MSVC 19.51 /O2 /Ob2 /MT, static CRT, no IPO
NeoScript : console.exe, Release x64, whole-program optimization off
Lua       : Lua 5.5.0 (official Win64 binary)
C++       : MSVC 19.51 /O2 /std:c++17 (x64)
```

## Executables and sources

| Name | File | Dispatch offset | SHA-256 (prefix) |
| --- | --- | ---: | --- |
| NeoCore | `neocore.exe` (CMake Release) | 9 | `07613ac147e379cc` |
| NeoScript | `Samples/console/x64/Release/console.exe` (NeoScript repository) | | `531b2a942dae97e9` |
| Lua | `lua55.exe` | | `0d20768e1b2b438f` |
| C++ | `Samples/bench/bench_cpp.exe` | | `71d3f8717d76477e` |

"Dispatch offset" is the position, within a 64-byte line, of the first instruction of
the dispatch sequence in the benchmark's `RunInternal` instantiation
(`Tools/bench/dispatch_offset.py`). This build sits at offset 9.

| Source | SHA-256 (prefix) |
| --- | --- |
| `bench.nc` | `8f5cfb3a2342c916` |
| `bench.ns` | `76d29c92dd8e5e5e` |
| `bench.lua` | `7fdc9d39636cacad` |

## Medians (ms)

| Case | NeoCore | NeoScript | Lua | C++ | Checksum |
| --- | ---: | ---: | ---: | ---: | ---: |
| loop_sum | 135 | 177 | 193 | 12.7 | 12497500 |
| float_math | 151 | 183 | 307 | 58.2 | 21666 |
| func_call | 102 | 135 | 157 | 4.3 | 12502500 |
| fib_recursive | 74 | 86 | 90 | 6.9 | 2178309 |
| array_rw | 29 | 42 | 47 | 2.5 | 25493856 |
| map_str | 35 | 36 | 39 | 61.3 | 90000 |
| string_ops | 34 | 50 | 144 | 13.5 | 438890 |
| particles | 36 | 48 | 49 | 3.4 | 10461222 |
| Sum of case medians | 596 | 757 | 1026 | 162.8 | |

## Per-round range (ms)

| Case | NeoCore | NeoScript | Lua | C++ |
| --- | ---: | ---: | ---: | ---: |
| loop_sum | 132-137 | 173-182 | 192-193 | 12.6-13.1 |
| float_math | 150-154 | 181-184 | 306-309 | 57.5-59.3 |
| func_call | 99-105 | 134-136 | 157-160 | 4.3-4.5 |
| fib_recursive | 73-75 | 86-88 | 89-91 | 6.8-7.0 |
| array_rw | 28-29 | 42-43 | 46-49 | 2.4-2.6 |
| map_str | 34-36 | 36-37 | 38-39 | 59.4-62.4 |
| string_ops | 33-35 | 50-51 | 143-147 | 13.5-13.9 |
| particles | 35-37 | 47-48 | 48-50 | 3.4-3.6 |

## Observations

- Against NeoScript the tree is faster in seven cases with separated ranges and within
  one round's spread in `map_str`; the sum of case medians is 0.79x NeoScript and
  0.58x Lua.

## What this comparison cannot isolate

- Code placement: shifting only the dispatch loop has moved single cases by up to
  about 25%, so differences between NeoCore builds are attributed to source changes
  only when the ranges separate at equal dispatch offsets.
- Results from other sessions are not comparable with these numbers: between the
  previous record and this one the unchanged NeoScript and Lua binaries moved by
  about 1-2%. Earlier snapshots of this file are in the repository history.
- The C++ reference is a ceiling, not a peer; its `map_str` case uses
  `std::unordered_map<std::string, int>` and is slower than the scripts, which hash
  interned keys once.
- Lua and NeoScript are separate binaries with their own build settings.
