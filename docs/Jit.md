# Optional tiered compilation

C1 uses [SLJIT](../ThirdParty/sljit/README.md) to compile eligible functions
on first entry. The bytecode and program image format stay unchanged. CMake
includes C1 by default on Windows x64, Linux x86-64 and Android arm64-v8a.
Use `-DNEOCORE_ENABLE_C1=OFF` to omit it. The native Windows x64 project
includes C1. Rebuild C++ hosts against the updated headers and library.

Execution defaults to off. The console accepts the option before or after a
command. Use `--stats` with a file or sample to see the number of functions
compiled, initial native entries, mapped bytes and optimized functions. A native entry can return control
to the VM for an arithmetic error.

```sh
neocore --jit off --file example.nc
neocore --file example.nc --jit on --stats
```

Pass the selection on each call to a Program or Instance. The next call uses
its own settings, including when resuming a suspended script.

```cpp
NeoCore::ExecutionLimits limits;
limits.enableJit = true;
auto result = program->Run(limits);
if (result.ok() && !result.suspended())
    result = program->Call("Sum", {NeoCore::Scalar::Int(100)}, limits);
if (result.suspended())
    result = program->Resume(0.0, 0, limits.enableJit);
auto stats = program->GetJitStats();
```

- The fast VM can enter compiled code in eligible scalar, void and list-returning
  functions. The VM handles the actual return, including ownership transfer,
  discarded results and frame cleanup. A native entry can execute only part of
  a function.
  C1 covers scalar moves, integer and floating-point arithmetic, conversions,
  comparisons, branches, loops and checked 64-bit int/float array loads and stores.
  Direct numeric lists support checked loads, stores and accumulating loads.
  Boolean lists and numeric and boolean fields in lists of records support
  checked reads and writes. Numeric fields also support addition and subtraction
  updates. Field offsets use the loader's physical layout. The emitter checks
  the outer index, row and field before each access and retains no row pointer.
  Integer range branches and Vector2 component reads can stay native.
  Float-to-integer conversion uses the backend conversion instruction. On x64,
  the ambiguous minimum-integer result goes back to the VM before writing the
  destination so that overflow and NaN retain the language semantics.
  Native code checks for a non-null, directly indexed list and an unsigned in-range
  index before reading the bucket. Allocation, resizing, records and invalid
  accesses retain VM handling. Float range branches retain unordered semantics.
  On null or out-of-range access the VM executes the original failing instruction.
  In loops with direct script calls or array creation, the VM keeps ownership of
  call frames and allocation. Native code can resume after those operations,
  collection reads, vector operations and completed built-in calls at compiler-
  registered bytecode positions. A balanced dispatch tree selects the position
  when there are many possible continuations.
  A direct local-result call in a loop can instead inline a one-argument integer
  leaf that adds, subtracts or multiplies by a constant and returns immediately.
  Calls requiring a prepared argument plan keep the VM transition. Each dispatch
  run remembers the most recent unsupported function to skip repeated lookups
  during recursion. For a direct self-call in the fast VM with JIT enabled,
  a verified one-argument integer base case of the form
  `if (n < constant) return n;` can return the argument without pushing a frame.
  Other recursive paths keep their VM stack checks and normal frame handling.
- Numeric map reads with literal string keys can cache a resolved value address
  per lookup site in a native invocation. The map identity must match. Cache
  space is bounded to 32 sites per function. Missing or non-interned keys use
  the interpreter. Map writes and external calls leave the native invocation,
  discarding the cache before changes to map storage. A subsequent native entry
  starts with empty slots. No map pointers are retained in shared code.
- The VM can read the stored Unicode character count for a non-null string
  with the built-in zero-argument `len()` method, including when JIT is disabled.
  String allocation, concatenation and null errors still use the VM.
  The VM handles returns and error reporting.
- The second tier targets adjacent integer or 64-bit floating-point operations. After 16 initial native
  entries, one thread attempts recompilation for eligible functions. A baseline
  native segment that executes at least 1,024 backward branch tests also makes
  the next function entry eligible. The counter is local to each native segment.
  There is no tier change in the middle of an active loop. Both thresholds are
  provisional. Within a basic block the emitter
  caches up to two integer results or eight floating-point results in registers.
  Checked float array reads can feed arithmetic directly. Switching between the
  two register banks writes back pending values to preserve reused stack slots. The emitter writes
  dirty slots back before joins, guards, calls and exits. If publication fails,
  the first version remains usable. This is a limited optimization tier, without
  global register allocation or speculative inlining.
  The optimized count records publications, not executions. Resuming after a VM
  operation does not increase the initial entry count.
- Unsupported instructions, closures, nested native reentry, debug information,
  profiling and constrained runs stay in the interpreter. An interrupted
  function resumes in the interpreter. A later eligible call can use C1.
- Instances of one compiled program share its code and cumulative counters.
  Turning C1 off bypasses the cache. The program releases the cache on destruction.
  The first request allocates an entry pointer and warmup counter per function. Mapped code is
  limited to 8 MiB per program and compilation to 4096 instructions per function.
  Cache exhaustion or a failed executable mapping leaves the function interpreted.
- `neocore_jit_smoke` checks code emission and execution. `neocore_jit_c1`
  compares the two execution modes, checks actual native entries and exercises
  fallback, errors and suspension. Both tests require permission to run local code.

## Windows x64 and Linux x86-64

Use an x64 toolchain from the repository root.

```sh
cmake -S . -B Build/jit -DNEOCORE_BUILD_JIT_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build Build/jit --config Release --target neocore_jit_smoke neocore_jit_c1
ctest --test-dir Build/jit -C Release -R "^neocore_jit" -V
```

## Android arm64-v8a

Use an Android NDK, Ninja and one connected ARM64 Android device or emulator.
The commands below use a POSIX shell and an NDK root in `ANDROID_NDK_ROOT`.

```sh
cmake -S . -B Build/jit-android -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release -DNEOCORE_BUILD_JIT_TESTS=ON
cmake --build Build/jit-android --target neocore_jit_smoke neocore_jit_c1
adb shell getprop ro.product.cpu.abi
adb push Build/jit-android/neocore_jit_smoke /data/local/tmp/neocore_jit_smoke
adb shell 'chmod 700 /data/local/tmp/neocore_jit_smoke && /data/local/tmp/neocore_jit_smoke'
adb push Build/jit-android/neocore_jit_c1 /data/local/tmp/neocore_jit_c1
adb shell 'chmod 700 /data/local/tmp/neocore_jit_c1 && /data/local/tmp/neocore_jit_c1'
```

The smoke test prints the CPU and runtime page size, checks generated code
and exits with status 0 on success. The expected results include
`int64=4294967293 f64=4.125 loop=5000050000`. Desktop CI runs the test.
Android CI builds the executable and checks its architecture and segment
alignment. Run it on both 4 KiB and 16 KiB page systems to test both at runtime.
A shell run covers the native binary. Test the packaged app separately under
its own process policy when integrating the engine.

## Cache lifetime and failure handling

- C1 serializes compilation per program. Once published, entry points are
  read atomically and the generated code runs outside the cache lock.
- `Begin(bytes)` rounds the requested block up to the runtime page size.
  The limit covers mapped code pages. SLJIT compiler storage and the sparse
  function index are separate. Multiple functions can share one block.
- `Emit` generates into a writable buffer owned by the cache. It rejects
  duplicate 32-bit function IDs and oversized functions. The caller owns the
  compiler and can free it after emission.
- `Publish` converts the block to read-execute and synchronizes the instruction
  cache before `Find` exposes any address. Published pages stay immutable.
  A failed permission change discards only the pending block.
- Call `Discard` to abandon a batch. A failed lookup leaves the caller free
  to interpret the function. Both versions remain mapped until program destruction.


## Focused array check

Run the same Release console twice with the following commands.

```sh
neocore --file Samples/bench/bench_chunk.nc --stats --jit off
neocore --file Samples/bench/bench_chunk.nc --stats --jit on
```

This synthetic workload fills and reads 32,768 integer cells. It excludes array
allocation and initial compilation. Each process warms up with 20 calls and reports
the best of five batches of 100 calls in microseconds. The batch checksum must be
417792000. With an available JIT and sufficient cache, expect one compiled function,
520 initial native entries and one optimized function. Use alternating processes
as described in [Benchmarking](Benchmarking.md). This is not a terrain generator
or a measurement of first-frame latency.


For floating-point arithmetic, repeat both commands with
`Samples/bench/bench_float_chunk.nc`. It uses an initialized array of 32,768
doubles and evaluates a polynomial and a sum. The batch checksum is 8908800.
The input initialization and first 20 calls are outside the timed region.
Compare the same script across revisions to isolate the effect of promotion.
