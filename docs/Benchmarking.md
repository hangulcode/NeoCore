# Benchmarking NeoCore

How timed measurements of NeoCore are taken, what they can and cannot show, and how
the readme table is refreshed. Follow this page for every number that is reported or
compared; the rules exist because code placement and session conditions have produced
differences of 20-30% between builds that execute the same instructions.

## What is measured

- **Suite:** [`Samples/bench/bench.nc`](../Samples/bench/bench.nc) runs eight cases
  (`loop_sum`, `float_math`, `func_call`, `fib_recursive`, `array_rw`, `map_str`,
  `string_ops`, `particles`). Each case runs one warmup plus `REPS` (five) repetitions
  inside the process and prints the best one as `case|microseconds|checksum`.
- **References:** `bench.ns` in the NeoScript repository, [`bench.lua`](../Samples/bench/bench.lua)
  and [`bench.cpp`](../Samples/bench/bench.cpp) implement the same algorithms statement
  for statement with the same repetition rule and print the same rows. Build the C++
  reference with [`build_cpp.bat`](../Samples/bench/build_cpp.bat) (`cl /O2 /std:c++17`).
- **Checksums:** every case prints a checksum; all processes of a session must agree,
  and the runner stops on the first mismatch. [`check.nc`](../Samples/bench/check.nc)
  checks the eight algorithms on small inputs without timers. The console's
  `neocore --bench-check` runs a separate nine-case correctness suite, including
  `read4_only`. The timed comparison below uses the eight cases in `bench.nc`.
- Other scripts in `Samples/bench` (`bench_call.nc`, `bench_dense.nc`, `mapbench.nc` and
  their `_check` files) are focused workloads for call, dense numeric and map paths and
  follow the same output format; they are not part of the readme table.

The NeoCore timing loops subtract two [`system.clock()`](API.md#utc-durations-and-elapsed-time)
readings. They measure elapsed seconds on every platform, including time
spent waiting. Older Linux and Android runs used process CPU time. For a
comparison across this change, measure both revisions with the same clock.

### Focused VM cases

Run `neocore --file Samples/bench/bench_vm_check.nc` for short, untimed checks.
The check and [timed driver](../Samples/bench/bench_vm.nc) use the same
[workloads](../Samples/bench/vm_cases.nc). They cover wide array reads and writes,
list and map copies and iteration, and each numeric and packed boolean array
reader. Construction is included once per case invocation. The standard
`array_rw` and `particles` cases use lists and do not measure array iteration.

```sh
python Tools/bench/measure.py --vm --quick Trial=path/to/trial.exe Base=path/to/base.exe
```

`--vm` selects only the focused cases and disables other language references.
Use the standard suite separately to check unrelated workloads.

## Before a timed run

1. Ask the user before starting. Video playback, other builds and background jobs must
   stop; the machine is otherwise idle for the whole session.
2. Build the console in Release with the same options for every build in the session.
   `NEOCORE_ENABLE_IPO` must be the same for all of them (off by default); IPO and non-IPO
   builds differ in either direction, so state which one was measured.
3. Run without `--debug`. Debug metadata changes the dispatch loop and is not the
   shipping configuration.
4. Do not run builds or tests while a session is in progress; run them before or after.

## Running the protocol

```sh
python Tools/bench/measure.py --rounds 5 --label <name> \
    NeoCore=Build/neocore/bin/Release/neocore.exe [Previous=<path to a worktree build>]
```

- The first `NAME=exe` is the build the ratios describe. More NeoCore builds (the parent
  commit, a variant) can be added; NeoScript, Lua and the C++ reference are included
  unless passed as `none`. Default paths are the NeoScript checkout next to this
  repository, `D:\util\lua-5.5_Win64_bin\lua55.exe` and `Samples/bench/bench_cpp.exe`;
  override them with the options or the `NEOCORE_BENCH_*` environment variables.
- One warmup round is followed by the measured rounds. In every round each executable
  runs once, in an order rotated by one position per round, so no program always
  follows the same predecessor.
- Per case, the value is the **median of the per-round results**; the per-round
  **min-max range** is kept beside it. A full five-round session with four executables
  takes about 80 seconds.
- Outputs go to `Build/bench-sessions/<label>/`: every process's stdout,
  `measurements.json` and `summary.md` with the readme-format table. The record also
  stores each executable's SHA-256 and each NeoCore build's dispatch offset.

## Reading the result

- **Ratios** are NeoCore's time divided by the other program's time, so `0.50x` means
  that program needed twice NeoCore's time and `11.5x` means it finished 11.5 times
  faster. The same rule applies to the sum row.
- **Sum of case medians** is the headline number. It is not process wall time: startup
  and compilation are excluded, and the three largest cases (`loop_sum`, `float_math`,
  `func_call`) make up about 60% of it, so a 25% change in `map_str` moves the sum by
  about 1.5%.
- **A difference is real only when the per-round ranges of the two builds separate.**
  Overlapping ranges are reported as "within one round's spread", whatever the medians say.
- **Sessions are not comparable with each other.** The references themselves moved by
  about 3% between two sessions on the same machine within a day. Compare builds only
  inside one session; compare sessions only through the references measured in both.
- The C++ reference is a ceiling, not a peer (its `map_str` uses
  `std::unordered_map<std::string, int>` and is slower than the scripts). Lua and
  NeoScript are separate binaries with their own build settings.

## Code placement

The dispatch sequence at the top of `RunInternal` is about 45 bytes. Where it starts
inside a 64-byte line changes some cases by up to 25% with byte-identical handler code:
`float_math`, `map_str` and `string_ops` have been sensitive, integer loops and calls
have not. Two builds of near-identical source can therefore differ by far more than a
real change.

- Report the offset with `python Tools/bench/dispatch_offset.py <neocore.exe>`; the last
  site (no timeout, no debugger, no profiling) is the one `neocore --file` runs. The runner stores it in the record.
- **Never insert NOPs for alignment.** This applies to the VM, benchmark variants
  and scripts. Do not add dummy operations or force the dispatch loop to a chosen
  address. Older reports describe padding experiments for historical context.
- Use the unmodified Release builds. Prefer matching offsets when they occur
  naturally. If offsets differ, report both and flag code placement as a possible
  cause. A timing difference alone cannot identify the responsible source change.
- Inspect the optimized machine code on hot paths, including the branches back to
  dispatch. A compiler may emit alignment NOPs even when the source contains none.
  Distinguish these from VM opcodes. Remove unnecessary work at the source and
  verify the generated code again after rebuilding. Keep benchmark binaries and
  shipping binaries free of manual machine-code edits.
- If the direction changes across naturally occurring layouts, report the variation
  and avoid claiming a general improvement.

## Quick checks during development

- `measure.py --quick NAME=exe NAME=exe` compares NeoCore builds only: three measured
  rounds after the warmup, and a copy of `bench.nc` with `REPS` set to three, written
  into the session directory. Checksums are unchanged. A pair of builds takes about
  40 seconds instead of two minutes.
- `--reps` and `--rounds` set the two counts separately; a `REPS` other than five
  disables the references, because their sources keep five.
- Quick runs decide whether to keep working on a change. The readme and its record use
  only the full protocol.
- Regressions and other checks may run concurrently with each other, but never while a
  timed session is running.

## Refreshing the readme table

1. Run the full protocol (five rounds) with the current tree, the previous readme
   commit's console (built in a worktree with the same options), NeoScript, Lua and C++.
2. Replace the table in `ReadMe.md` under "Performance test results" with the first
   NeoCore build's row values. Use integer milliseconds for NeoCore, NeoCore JIT
   and Lua, and one decimal for C++. Keep only the `Lua vs NeoCore` ratio in the
   readme table, with two decimals. Update the bullets only with facts the session shows (which
   cases are faster, which ranges overlap).
3. Rewrite [`docs/FourWayBenchmark.md`](FourWayBenchmark.md) as the record of that
   session: method, environment, executables with hashes and dispatch offsets, medians,
   per-round ranges, any naturally matched offsets, observations, and what the
   comparison cannot isolate. Earlier records stay in the repository history.
4. State the dispatch offsets of the compared NeoCore builds and identify cases
   sensitive to layout. Report unmatched offsets as a limitation.
5. Commit the code change and the readme/record refresh separately; commit messages
   carry no performance numbers.
