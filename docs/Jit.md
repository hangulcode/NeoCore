# Optional JIT compilation at load time

C1 uses [SLJIT](../ThirdParty/sljit/README.md) to compile every script function
before the first instance initializes its globals. This includes unused functions,
lambdas, compiler helpers, top-level code and the global initializer when present.
Compiling a function never runs its body. The bytecode and image format stay unchanged.
CMake includes C1 by default on Windows x64, Linux x86-64 and Android arm64-v8a.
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
| `compile_failures` | Execution failures caused by an invalid native entry or resume position |
| `optimized` | Functions with a published optimized version |
| `code_bytes` | Executable pages mapped for both tiers |
| `prepare_ms` | Elapsed time in milliseconds for the first successful JIT preparation, including allocation, baseline publication and optimization |

`Program::GetJitStats().prepareNanoseconds` exposes the same duration in
nanoseconds. It is zero with JIT disabled. Read it once per newly compiled
program when accumulating load time. Instances reuse the original value.

Inlined calls and runtime helper calls do not count as new native entries.
Instances share code and program counters. After a successful load, `compiled`,
`optimized` and `code_bytes` stay constant across calls, resumes, resets and new
instances. Loading a different program allocates a separate cache. The JIT VM adds the execution counts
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

## Load and execution

`Runtime::Prepare` builds both tiers without creating an instance. This lets
hosts validate an entire set of programs before initializing any of them.
Both `Compile` and `LoadImage` prepare native code when they create the
default instance. Budget for this work during loading, including for functions
that the session might never call. `CompileImage` only produces portable
bytecode. Loading that image into a JIT runtime builds code for the current
machine. Additional instances of the same program share the prepared code.

On a JIT runtime, `Runtime::Prepare` and `Runtime::Compile` reject
`debug = true` before resolving imports or compiling source. Both return
a null program and report `JIT does not support debugging` with the source
name. This option error leaves `HasJitFailure()` unchanged. The same runtime
can still prepare and execute programs with debug information disabled.
`CompileImage` can still produce a debug image. Load it on an interpreter
runtime because JIT runtimes reject debug images.

C1 builds baseline code for every function in bytecode order. It then builds
optimized versions for eligible functions within the remaining cache budget.
New calls use the best published version immediately. Resumes at an intermediate
instruction always use the baseline address table. Execution never invokes
the compiler, publishes more pages or switches to the interpreter.
Script data, VM stacks and host calls can still allocate memory during execution.

## Execution and limits

- `Runtime::IsJitAvailable()` probes code generation and executable page
  publication. Use it at startup only. Creation with JIT enabled checks
  availability itself and fails if JIT is unavailable. A host can create
  an interpreter runtime before loading any scripts in that case.
- `IsJitEnabled()` reports the mode of a live VM. Its debugger is available
  only in interpreter mode. The interpreter has no JIT probes in its
  instruction loop.
- If baseline preparation fails during `Prepare`, `Compile` or `LoadImage`,
  the call returns no program and reports the error before any script runs.
  `HasJitFailure()` stays true for the lifetime of the VM and further
  execution is rejected.
  A control thread can poll the flag while the owner keeps the VM alive. Script errors and rejected options do not set this flag.
  Stop that session and start a fresh interpreter VM for debugging.
  Never replay a failed call automatically, since it may have side effects.
- Debugging and debug images, profiling, timeouts, instruction budgets and
  cancellable job execution require JIT off. The CLI rejects `--jit on` with
  `--debug`, `--debug-smoke`, `--dap` or `--profile`. Use `--jit off` for
  these features. JobPool workers load images in separate interpreter runtimes
  so they can respond to cancellation. A build without JIT rejects an explicit
  request to use it.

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
  Direct calls use the published entry array without a warmup counter or
  compiler lookup.
- A zero-argument `list.len()` or `array.len()` immediately following a
  matching integer-result plan reads the count directly. The result fills
  the entire 64-bit window slot. Null receivers run the original preparation
  and API handler so the error location and call stack are preserved.
- Scalar math calls can pass one to three binary64 arguments directly to a
  native function. The compiler checks the registered body, argument and
  result types, and the call plan at load time. The call must write a local
  result and require no slot initialization or reference cleanup.
  Eligible functions are
  - One argument — `abs`, `acos`, `asin`, `atan`, `ceil`, `floor`, `round`, `sin`,
    `cos`, `tan`, `log`, `log10`, `exp`, `deg`, `rad`, `sqrt`, `trunc`, `fract`,
    `sinh`, `cosh`, `tanh`, `Sign`, `Clamp01`, `SmoothStep01` and `WrapAngle`.
  - Two arguments — `pow`, `hypot`, `atan2`, `fmod`, `Min`, `Max` and `Repeat`.
  - Three arguments — `Clamp`, `Lerp`, `MoveToward`, `InverseLerp` and `SmoothStep`.

  The argument sequence can contain up to five instructions in total,
  including payload copies, floating literals and floating arithmetic
  (`+`, `-`, `*`, `/` and negation). For example, `math.sqrt(x*x + y*y)`
  can pass the sum directly in a register. Intermediate local results are
  also stored in their frame slots. The compiler preserves evaluation order
  and writes the result after reading all arguments. Reads from the outgoing
  window, in-place updates, branches, indexing or another call inside this
  sequence keep the ordinary path. A short wrapper returning an eligible
  result can also be inlined. The original instructions remain available
  when resuming a partially prepared call.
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
- The optimizer selects adjacent arithmetic, numeric branches and repeated
  scalar row accesses at load time. Within a basic block the emitter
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
  optimization. The emitter scans backward over loop bodies and considers up to
  eight distinct owning slots, ranked by the number of read sites. For up
  to two slots the optimized code keeps a data address and a count in
  registers after the first direct access. It checks each index against the
  count and reads each element again, so element writes remain visible.
  Indirect list storage uses the existing handler. All generated calls
  invalidate these registers, including calls that could change a receiver
  through an alias, grow storage or reenter the VM. The registers belong to
  the current invocation. No shared code contains runtime collection pointers.
- Every function has a baseline continuation table. Optimized functions with
  a `switch` keep their own jump targets. Disabling JIT bypasses the cache.
- `neocore_jit_smoke` checks code emission and execution. `neocore_jit_c1`
  compares the two execution modes, checks actual native entries and exercises
  unsupported options, errors and suspension. Both tests require permission to run local code.

## Windows x64 exception handling

A native exception raised inside a host callback may need to cross several
generated script frames to reach a host `__except` block or an unhandled
exception filter. C1 records the prologue operations as SLJIT emits them,
including nonvolatile register pushes, stack allocation and XMM saves.
Both baseline and optimized code use the
[Windows x64 unwind format](https://learn.microsoft.com/en-us/cpp/build/exception-handling-x64).

The cache fills each block with code from the front and aligned unwind
records from the back. Adjacent functions with identical records can share
one record. A sorted `RUNTIME_FUNCTION` table describes the address range
of each function. Both the table and the records count toward the program's
code budget. After setting read-execute permissions, C1 calls
[`RtlAddFunctionTable`](https://learn.microsoft.com/en-us/windows/win32/api/winnt/nf-winnt-rtladdfunctiontable)
once per block before making any entry callable. Registration failure
discards that block under the usual baseline or optimization failure policy.
The cache calls [`RtlDeleteFunctionTable`](https://learn.microsoft.com/en-us/windows/win32/api/winnt/nf-winnt-rtldeletefunctiontable)
before releasing the block. If removal fails the mapping stays alive so
that Windows can still read the registered table.

These records let Windows unwind native frames. They do not provide script
symbols or make the VM safe to resume after a native fault. For diagnostics
that need every generated frame, use `RtlLookupFunctionEntry` and
`RtlVirtualUnwind`. A fast stack capture may stop at the first JIT frame.

With MSVC, CTest runs `neocore_jit_unwind` in separate processes for nested,
recursive and optimized calls. Each case checks a host-generated SEH
exception with a local handler and, in another process, a global filter.
Run outside a debugger so it does not intercept the exception. The smoke
test checks the shared table, a large stack allocation and deregistration.

## Windows x64 and Linux x86-64

Use an x64 toolchain from the repository root.

```sh
cmake -S . -B Build/jit -DNEOCORE_BUILD_JIT_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build Build/jit --config Release --parallel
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

- Preparation runs once per program. C1 publishes the complete entry table
  only after both passes finish. Execution reads the table by function ID.
- A program can map up to 32 MiB of executable pages across both passes.
  The limit excludes compiler scratch memory, continuation tables and the
  temporary function index. The index is released after preparation.
- The first block starts at one system page. Subsequent blocks grow with
  mapped usage up to a preferred size of 64 KiB, bounded by the remaining
  budget. A single large function can require a larger block. Each function
  starts at a 16-byte boundary. The allocator checks the maximum emitted size
  before writing and advances by the actual size.
- Once a block fills, C1 changes it from writable to read-execute and
  synchronizes the instruction cache. Published pages stay immutable.
  C1 frees each SLJIT compiler immediately after emitting its function.
- Failure during the baseline pass releases the entire incomplete cache.
  The optional pass uses separate blocks so allocation or publication
  failure leaves every baseline and all previously published optimizations
  usable. Program destruction releases both versions.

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
Compare the same script across revisions and report load time separately.
