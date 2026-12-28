# Four-way benchmark snapshot (2026-12-29)

This records the eight-case benchmark for NeoCore commit `709b7d1`,
measured in one session against the NeoScript console, Lua 5.5 and
the C++ reference. All eight checksums matched in every process of every round. The
summary table in [ReadMe.md](../ReadMe.md#performance-test-results) is derived from this
record, and [Benchmarking.md](Benchmarking.md) describes the method.

## Method

- Session 2026-12-28 16:18:30-16:19:48 UTC. One warmup round followed by five measured rounds;
  each round runs the executables serially in an order rotated by one position.
  Runner: `Tools/bench/measure.py --rounds 5 --label fourway-20261229`,
  pinned to the performance cores.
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
| NeoCore | `neocore.exe` (CMake Release) | 26 | `0e61f9c3c5d9a310` |
| NeoScript | `Samples/console/x64/Release/console.exe` (NeoScript repository) | | `531b2a942dae97e9` |
| Lua | `lua55.exe` | | `0d20768e1b2b438f` |
| C++ | `Samples/bench/bench_cpp.exe` | | `71d3f8717d76477e` |

"Dispatch offset" is the position, within a 64-byte line, of the first instruction of
the dispatch sequence in the benchmark's `RunInternal` instantiation
(`Tools/bench/dispatch_offset.py`). This build sits at offset 26, read by hand because
the script does not recognize the register used in this build.

| Source | SHA-256 (prefix) |
| --- | --- |
| `bench.nc` | `1848bbda2e478830` |
| `bench.ns` | `76d29c92dd8e5e5e` |
| `bench.lua` | `7fdc9d39636cacad` |

## Medians (ms)

| Case | NeoCore | NeoScript | Lua | C++ | Checksum |
| --- | ---: | ---: | ---: | ---: | ---: |
| loop_sum | 136 | 175 | 193 | 12.6 | 12497500 |
| float_math | 149 | 180 | 311 | 58.1 | 21666 |
| func_call | 95 | 133 | 156 | 4.2 | 12502500 |
| fib_recursive | 73 | 86 | 89 | 6.8 | 2178309 |
| array_rw | 29 | 42 | 47 | 2.4 | 25493856 |
| map_str | 32 | 36 | 40 | 60.3 | 90000 |
| string_ops | 32 | 50 | 144 | 13.5 | 438890 |
| particles | 36 | 48 | 49 | 3.4 | 10461222 |
| Sum of case medians | 582 | 750 | 1029 | 161.3 | |

## Per-round range (ms)

| Case | NeoCore | NeoScript | Lua | C++ |
| --- | ---: | ---: | ---: | ---: |
| loop_sum | 132-136 | 174-176 | 192-193 | 12.4-12.9 |
| float_math | 148-151 | 178-181 | 308-324 | 57.2-58.6 |
| func_call | 95-106 | 131-134 | 155-157 | 4.1-4.2 |
| fib_recursive | 72-77 | 84-86 | 88-90 | 6.6-6.9 |
| array_rw | 28-29 | 41-43 | 46-48 | 2.3-2.8 |
| map_str | 31-32 | 35-37 | 39-41 | 58.7-61.6 |
| string_ops | 31-33 | 49-52 | 142-145 | 13.2-13.5 |
| particles | 36-36 | 46-49 | 48-50 | 3.4-3.5 |

## Observations

- Against NeoScript the tree is faster in all eight cases with separated ranges; the
  sum of case medians is 0.78x NeoScript and 0.57x Lua.

## What this comparison cannot isolate

- Code placement: shifting only the dispatch loop has moved single cases by up to
  about 25%, so differences between NeoCore builds are attributed to source changes
  only when the ranges separate at equal dispatch offsets.
- Results from other sessions are not comparable with these numbers: between the
  previous record and this one the unchanged NeoScript and Lua binaries moved by
  about 1% or less in the sum. Earlier snapshots of this file are in the repository history.
- The C++ reference is a ceiling, not a peer; its `map_str` case uses
  `std::unordered_map<std::string, int>` and is slower than the scripts, which hash
  interned keys once.
- Lua and NeoScript are separate binaries with their own build settings.
