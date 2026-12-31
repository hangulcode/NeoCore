# Optional tiered compilation

C1 uses [SLJIT](../ThirdParty/sljit/README.md) to compile whole functions, including
the global initializer, on first entry. The bytecode and program image format stay unchanged. CMake
includes C1 by default on Windows x64, Linux x86-64 and Android arm64-v8a.
Use `-DNEOCORE_ENABLE_C1=OFF` to omit it. The native Windows x64 project
includes C1. Rebuild C++ hosts against the updated headers and library.

Execution defaults to off. The console accepts the option before or after a
command. Use `--stats` with a file or sample to check which paths executed.

| Counter | Meaning |
| --- | --- |
| `compiled` | Functions with published baseline code, including global code |
| `native_calls` | Entries at the start of a compiled function, including direct calls |
| `direct_calls` | Compiled entries called directly by another native frame |
| `resumed` | Entries at an intermediate bytecode position in baseline code |
| `guard_failures` | Failed native checks reported by JIT runtime handlers |
| `compile_failures` | Executions aborted because a native entry could not be created |
| `optimized` | Functions with a published optimized version |
| `code_bytes` | Executable pages mapped for both tiers |

Inlined calls and runtime helper calls do not count as new native entries.
Instances share program counters. The JIT VM adds the execution counts
when leaving compiled execution. Rejected options never enter generated code.
Rebuild C++ users of `JitStats` after updating the library.

```sh
neocore --jit off --file example.nc
neocore --file example.nc --jit on --stats
```

Choose the execution mode when creating a runtime. This applies to all
programs and instances on that VM, including nested calls and resumes.

```cpp
NeoCore::Error error;
NeoCore::RuntimeOptions options;
options.enableJit = true;
auto runtime = NeoCore::Runtime::Create(error, options);
if (runtime) {
    auto program = runtime->Compile(source, error);
    if (program) {
        auto result = program->Run();
        if (result.suspended())
            result = program->Resume();
        auto stats = program->GetJitStats();
    }
}
```

For standalone `Program::Compile` or `Program::LoadImage`, set
`CompileOptions::enableJit` to select the private runtime's mode. Existing
runtimes keep their mode. Migrate callers by moving the old
`ExecutionLimits::enableJit` setting to creation and removing the third
argument to `Resume`.

## Execution and limits

- `Runtime::IsJitAvailable()` probes code generation and executable page
  publication. Use it at startup only. Creation with JIT enabled checks
  availability itself and fails if JIT is unavailable. A host can create
  an interpreter runtime before loading any scripts in that case.
- `IsJitEnabled()` reports the mode of a live VM. Its debugger is available
  only in interpreter mode. The interpreter has no JIT probes in its
  instruction loop.
- `HasJitFailure()` latches a native compilation failure for the lifetime
  of the VM. It can be polled from a control thread while the owner keeps
  the VM alive. Script errors and rejected options do not set this flag.
  Stop that session and start a fresh interpreter VM for debugging.
  Never replay a failed call automatically, since it may have side effects.
- Debugging and debug images, profiling, timeouts, instruction budgets and
  cancellable job execution require JIT off. The CLI rejects `--jit on` with
  `--debug`, `--debug-smoke`, `--dap` or `--profile`. Use `--jit off` for
  these features. A build without JIT rejects an explicit request to use it.

- With JIT enabled, unrestricted execution starts in compiled code. The emitter
  translates every instruction in a function. Arithmetic, moves of scalar
  payloads, numeric branches, loops and common checked collection accesses
  use native instructions. Strings, closures, object ownership, call plans,
  built-ins and other complex operations call a runtime handler selected at
  compile time. These handlers share the interpreter's value and cleanup rules.
  After a `switch` lookup, generated code checks the destination and jumps
  to the corresponding label in the current tier. Both tiers flush pending
  writes at branch targets.
- Direct script calls establish a VM frame and call the callee's current
  native entry. Return handlers transfer results and restore the caller,
  including the frame address after stack growth.
  At 32 nested native calls the worker unwinds the native chain and starts a
  new one at the callee. The VM stack and its existing limits still apply.
- Both tiers reserve the [loader-selected scalar leaves](TypedStorage.md#scalar-call-inlining)
  first. The compiler uses the remaining space in the 63-instruction budget
  per caller for eligible leaves of up to 20 instructions each. It prepares
  additional bodies in a fixed local array and leaves the shared image intact.
  A leaf can take multiple arguments, branch forward, return a local value,
  constant or current global value, and read scalar arrays, lists and numeric
  or boolean fields of list rows. A full JIT inline body may store a local
  integer or float in a global payload slot immediately before returning
  that same local. Only the source slot moves into the caller's window.
  A guard in the caller after the return preserves the completed store.
  Partial bodies and shared interpreter expansions exclude this write.
  The scalar path excludes row writes, captures, owned slots and backward
  branches. Generated code checks
  the reserved space in the caller's outgoing window and grows the
  stack on demand. A successful return copies only the result to the caller.
  A failing guard restores the original call frame and instruction position
  using the live slots, without replaying earlier operations. An indirect
  list read uses the same frame restoration and resumes compiled execution
  after the read. Specialized paths handle a single integer operation and
  the argument-returning base case of direct recursion.
- After reserving scalar leaves, the JIT may inline a chain of up to three
  functions. Each body can contain at most one eligible direct script call.
  It reserves space for chains inside loops before spending the remaining
  budget on other extensions. The loop scan walks backwards from branches
  to earlier instructions. Each body must fit the 20-instruction limit and
  all bodies count against the same 63-instruction caller budget.
  The compiler checks the combined stack window before entering the chain.
  If only a nested frame would require growth, the worker enters the outer
  function in compiled code and lets the actual branch determine whether to
  grow the stack. On guard failure it restores each active frame from its
  original 32-bit call position without replaying previous operations.
- A function can start with up to three consecutive numeric or boolean tests
  that all skip the same short return path. The tests read only arguments,
  constants or globals. The JIT can inline this path even when the rest of
  the function contains a loop. The tests and return path count against the
  same size limits. If any test branches to the shared destination, execution
  enters the original JIT function with the evaluated arguments intact.
  Guard failures inside the return path restore its frame and resume error
  handling at the failing instruction.
- A separate path recognizes a global string list read by argument index
  followed by a switch or a chain of literal equality tests. A leading
  condition may skip the chain. Each choice must immediately return a
  scalar constant or global. The default may call a matching switch on
  the same element. The only owned slot in each body must be the string
  temporary consumed by the tests. Generated code borrows the element
  during each lookup, compares string contents and uses the program's
  switch table. No list or string pointer survives the lookup. A missing
  list or invalid index takes the ordinary JIT call before any result is
  written, preserving the original error and stack trace.
- Direct script calls with a loader-verified sequence of scalar argument
  copies can skip call-plan selection when the window needs no initialization
  or ownership cleanup. Regular frame entry still checks capacity and saves
  the caller. Calls and returns publish the current frame and available
  slots directly. A prepared window has no space available for inline calls.
  Calls to an existing entry whose warmup is complete use an acquire load
  of the published target. A missing target still goes through compilation.
- A zero-argument `list.len()` or `array.len()` immediately following a
  matching integer-result plan reads the count directly. The result fills
  the entire 64-bit window slot. Null receivers run the original preparation
  and API handler so the error location and call stack are preserved.
- Scalar math calls with one or two floating-point arguments can use a
  direct native call. The compiler checks the registered body and the call
  plan. It accepts a single copy, floating literal or floating arithmetic
  instruction per argument, with inputs outside the outgoing window.
  Eligible operations are `abs`, `ceil`, `floor`, `sin`, `cos`, `sqrt`, `Clamp01`,
  `SmoothStep01`, `hypot`, `atan2`, `fmod`, `Min` and `Max`. The JIT uses the same
  scalar implementations as the built-ins. A short wrapper returning the
  result can also be inlined. Original argument and call instructions remain
  available for resuming a partially prepared call.
- Continuations use the worker's saved function and instruction position.
  Each baseline instruction has a native address. Transfers such as a
  coroutine switch, a function-value call, or a resumed sleep can enter that
  code directly. A continuation always uses the baseline version because
  optimized registers can be live at intermediate positions. A suspended
  script resumes in its original VM mode.
- C++ exceptions are caught at runtime boundaries and rethrown after the
  generated frames return. Arithmetic and bounds guards identify the exact
  failing instruction before writing the destination. The JIT VM calls its
  typed failure handler and uses common runtime error and cleanup services.
- Numeric map reads with literal string keys can cache a resolved value
  address for up to 32 lookup sites per invocation. The map identity must
  match. A call or write invalidates these addresses. Functions with more
  sites use ordinary runtime lookups. Shared code holds no map pointers.
- In both tiers a range loop writes back the incremented counter and compares
  the same register with the loop limit.
- The second tier targets adjacent arithmetic, numeric branches and repeated
  scalar row accesses. After 16 initial native entries, one thread attempts
  recompilation for eligible functions. A baseline
  native segment that executes at least 1,024 backward branch tests also makes
  the next function entry eligible. The counter is local to each native segment.
  There is no tier change in the middle of an active loop. Both thresholds are
  provisional. Within a basic block the emitter
  caches up to two integer results or eight floating-point results in registers.
  Checked float array reads can feed arithmetic directly. Switching between the
  two register banks writes back pending values to preserve reused stack slots. The emitter writes
  dirty slots back before joins, guards, calls and exits. Numeric branches
  can compare the registers directly after writing the slots back.
  Adjacent row accesses can share the checked data address and field bound
  for the same list and index. A larger field still needs a bounds check.
  Scalar addition and subtraction can preserve the address if neither input
  slot identifying the row changes. Numeric and boolean branches preserve
  the address and bound on the fall-through path. A boolean test uses a
  separate register even when it must load a different value. Jump targets
  and other intervening instructions invalidate the address and bound.
  An immediate comparison or boolean branch can consume the last row read
  directly. These values stay in scratch registers and are never needed at
  a baseline resume point.
  If publication fails,
  the first version remains usable. This is a limited optimization tier, without
  global register allocation or speculative inlining.
- Loops that read numeric or boolean lists and arrays can also qualify for
  promotion. The emitter scans backward over loop bodies and considers up to
  eight distinct owning slots, ranked by the number of read sites. For up
  to two slots the optimized code keeps a data address and a count in
  registers after the first direct access. It checks each index against the
  count and reads each element again, so element writes remain visible.
  Indirect list storage uses the existing handler. All generated calls
  invalidate these registers, including calls that could change a receiver
  through an alias, grow storage or reenter the VM. The registers belong to
  the current invocation. No shared code contains runtime collection pointers.
- The first request creates a table of function entries and warmup counters.
  Only compiled functions get continuation tables. Optimized functions with
  a `switch` keep their own jump targets. The code cache maps up
  to 32 MiB per program on demand. Published pages are executable and
  read-only. If a baseline entry cannot be compiled or mapped, the call fails.
  Cache exhaustion can occur during a run, after earlier instructions have
  taken effect. Failure to optimize leaves the native baseline usable.
  Disabling JIT bypasses the cache. Destroying the program releases it.
- `neocore_jit_smoke` checks code emission and execution. `neocore_jit_c1`
  compares the two execution modes, checks actual native entries and exercises
  unsupported options, errors and suspension. Both tests require permission to run local code.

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
- Call `Discard` to abandon a batch. A failed baseline compilation stops
  the current session. Both versions remain mapped until program destruction.


## Focused array check

Run the same Release console twice with the following commands.

```sh
neocore --file Samples/bench/bench_chunk.nc --stats --jit off
neocore --file Samples/bench/bench_chunk.nc --stats --jit on
```

This synthetic workload fills and reads 32,768 integer cells. It excludes array
allocation and initial compilation. Each process warms up with 20 calls and reports
the best of five batches of 100 calls in microseconds. The batch checksum must be
417792000. With an available JIT and sufficient cache, expect the global initializer and the chunk function to compile, with 520
calls to the chunk function and one optimized function. Use alternating processes
as described in [Benchmarking](Benchmarking.md). This is not a terrain generator
or a measurement of first-frame latency.


For floating-point arithmetic, repeat both commands with
`Samples/bench/bench_float_chunk.nc`. It uses an initialized array of 32,768
doubles and evaluates a polynomial and a sum. The batch checksum is 8908800.
The input initialization and first 20 calls are outside the timed region.
Compare the same script across revisions to isolate the effect of promotion.
