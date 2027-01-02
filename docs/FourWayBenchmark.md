# Four-way benchmark snapshot (2027-01-02)

This records the eight-case benchmark for NeoCore commit `c0ef1c2`,
measured in one session as the interpreter and with the [JIT](Jit.md), against Lua 5.5
and the C++ reference. All eight checksums matched in every process of every round. The
summary table in [ReadMe.md](../ReadMe.md#performance-test-results) is derived from this
record, and [Benchmarking.md](Benchmarking.md) describes the method.

## Method

- Session 2027-01-02 08:44:42-08:46:02 UTC. One warmup round followed by five measured rounds;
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
| NeoCore, NeoCore JIT | `neocore.exe` (CMake Release) | 61 | `1518edee0c43afd5` |
| Previous record's commit `e230866` | `neocore.exe` (CMake Release) | 39 | `4e29303d82bac774` |
| Lua | `lua55.exe` | | `0d20768e1b2b438f` |
| C++ | `Samples/bench/bench_cpp.exe` | | `71d3f8717d76477e` |

"Dispatch offset" is the position, within a 64-byte line, of the first instruction of
the dispatch sequence in the benchmark's `RunInternal` instantiation
(`Tools/bench/dispatch_offset.py`). Both offsets were read by hand because
the script does not recognize the register used in these builds. Compiled code does not
use this loop.

| Source | SHA-256 (prefix) |
| --- | --- |
| `bench.nc` | `df9a45bf473000ee` |
| `bench.lua` | `7fdc9d39636cacad` |

## Medians (ms)

| Case | NeoCore | NeoCore JIT | Lua | C++ | Checksum |
| --- | ---: | ---: | ---: | ---: | ---: |
| loop_sum | 132 | 24 | 194 | 12.6 | 12497500 |
| float_math | 151 | 83 | 312 | 58.6 | 21666 |
| func_call | 80 | 15 | 158 | 4.4 | 12502500 |
| fib_recursive | 76 | 39 | 90 | 6.8 | 2178309 |
| array_rw | 29 | 10 | 47 | 2.5 | 25493856 |
| map_str | 28 | 16 | 40 | 61.6 | 90000 |
| string_ops | 31 | 25 | 147 | 13.6 | 438890 |
| particles | 39 | 7 | 49 | 3.5 | 10461222 |
| Sum of case medians | 566 | 219 | 1037 | 163.6 | |

## Per-round range (ms)

| Case | NeoCore | NeoCore JIT | Lua | C++ |
| --- | ---: | ---: | ---: | ---: |
| loop_sum | 132-134 | 22-24 | 193-199 | 12.4-13.1 |
| float_math | 150-153 | 82-84 | 310-323 | 57.4-60.6 |
| func_call | 78-81 | 14-15 | 157-164 | 4.2-4.5 |
| fib_recursive | 75-78 | 39-42 | 88-92 | 6.7-7.1 |
| array_rw | 29-29 | 10-11 | 46-48 | 2.4-2.5 |
| map_str | 28-30 | 15-16 | 36-42 | 60.5-61.8 |
| string_ops | 31-32 | 25-26 | 143-149 | 13.5-13.9 |
| particles | 39-40 | 7-7 | 49-52 | 3.5-3.6 |

## Observations

- The interpreter is faster than Lua in all eight cases with separated ranges; the sum
  of case medians is 0.55x Lua.
- The JIT is faster than the interpreter in all eight cases with separated ranges; its
  sum is 0.39x the interpreter and 0.21x Lua.
- The JIT sum is 1.34x the C++ reference. Without `map_str`, where the C++ reference is
  slow, it is 1.99x.
- The interpreter sum is 0.99x that of `e230866`, timed in the same session. `map_str`
  (0.89x), `string_ops` (0.95x) and `particles` (0.96x) are faster with separated ranges; the
  other cases overlap. The dispatch offsets differ, so code placement is a possible cause.

## What this comparison cannot isolate

- Code placement: shifting only the dispatch loop has moved single cases by up to
  about 25%, so differences between NeoCore builds are attributed to source changes
  only when the ranges separate at equal dispatch offsets.
- Results from other sessions are not comparable with these numbers: between the
  previous record and this one the unchanged Lua and C++ binaries moved by about
  1% in the sum. Earlier snapshots of this file are in the repository history.
- The C++ reference is a ceiling, not a peer; its `map_str` case uses
  `std::unordered_map<std::string, int>` and is slower than the scripts, which hash
  interned keys once.
- Lua is a separate binary with its own build settings.
