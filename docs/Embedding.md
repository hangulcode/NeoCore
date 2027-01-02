# Embedding NeoCore

For runtime error snapshots, boundary regressions and opt-in function/host call
profiling, see [Runtime diagnostics](RuntimeDiagnostics.md).

Include [NeoCore.h](../NeoSource/NeoCore.h) and link `NeoCore::Runtime` in CMake.
Native Windows hosts reference `Windows/NeoCore.vcxproj`; the outputs follow
`NeoCore32/64[-d].lib`. The library and public C++ API require C++11. Modern MSVC's
default C++14 mode does not change that source-compatibility requirement.
CMake keeps a newer C++ standard selected by a parent project. The desktop
build includes regression tests by default. To omit them in an embedded
build, set `NEOCORE_BUILD_TESTS` to `OFF` before `add_subdirectory(NeoCore)`.
Use UTF-8 for both source and execution character sets (`/utf-8` on MSVC).

**Choose either NeoCore or NeoScript for each host process.** NeoCore ships
its own backend. When migrating a host, exclude the separate NeoScript headers,
sources, libraries and plugins from the NeoCore build. Use the public
`NeoCore.h` header. The `NeoScript.h` file in this repository is internal.

The two backends use overlapping C++ names for incompatible types and functions.
Mixing them can cause redefinition errors, duplicate symbols or calls into the
wrong runtime even when linking succeeds. Changing link order does not make
the combination safe.

Hosts can link their own yyjson and PCRE2 alongside NeoCore in either order.
NeoCore prefixes the external symbols of its bundled copies with `neocore_`,
including the internal PCRE2 tables. This keeps the bundled decimal rounding
and regex fixes independent of the host's library versions and build options.
Use each library's usual headers for host code. The prefix headers are private
to NeoCore implementation files.

For source builds, compile [NeoJsonVendor.cpp](../NeoSource/NeoJsonVendor.cpp)
as C++11 and [NeoRegexVendor.c](../NeoSource/NeoRegexVendor.c) as C99 alongside
the other core files. Each includes the vendor implementation. Compile each
wrapper once and leave the individual `ThirdParty` sources out of the build.

Enable C++ exceptions in the NeoCore sources and in host code that
implements callbacks. Use `/EHsc` on MSVC and keep exception handling
enabled on GCC and Clang. In particular, a build that only warns about
missing stack unwinding can skip local destructors when a callback
throws. The C++ sources can be built with RTTI disabled. A C host can
use [the C bridge](../Unity/NeoCore/README.md#calling-a-script-from-c)
and build the C++ library separately with exceptions enabled.

The CMake and Windows MSBuild projects disable fast math for NeoCore. If you
compile the sources directly, use `/fp:precise` with MSVC or `-fno-fast-math`
with GCC and Clang in all configurations, including Release. Fast math can change
comparison results and invalidate [NaN and infinity checks](API.md#mathematics-and-vectors).

```cpp
NeoCore::Error error;
auto runtime = NeoCore::Runtime::Create(error);
if (!runtime) throw std::runtime_error(error.message);
auto program = runtime->Compile(
    "export int Add(int a,int b){return a+b;}", error, "example.nc");
if (!program) throw std::runtime_error(error.message);
auto instance = program->CreateInstance(error);
if (!instance) throw std::runtime_error(error.message);
NeoCore::Result result = instance->Call("Add", {
    NeoCore::Scalar::Int(2), NeoCore::Scalar::Int(3) });
if (!result.ok() || result.suspended()) throw std::runtime_error(result.error.message);
const std::int64_t sum = result.value.asInt();
```

Check every error/result in application code. Both runtime and isolated program
compilation check NeoCore source first; neither exposes dynamic compilation as a
fallback. A host schema and callbacks are supplied through the `Runtime::Create`
overload taking `HostBindings`; see [HostBindings.md](HostBindings.md).

## WebAssembly with Emscripten

Use the interpreter. The CMake build enables C++ exceptions for compilation
and linking and compiles `NeoJsonVendor.cpp` with `-O2` even in Debug.
At `-O0` the generated JSON reader can exceed the WebAssembly local variable
limit. When building the sources yourself, apply the same optimization to
that file and pass `-fexceptions` to the C++ compiler and final linker.
Keep exceptions enabled in the host so script errors can return to the caller.

The Emscripten build defaults to tests and examples off. With an active
Emscripten SDK and Node.js, build and run the focused checks from the
repository root.

```sh
emcmake cmake -S . -B Build/wasm -DCMAKE_BUILD_TYPE=Release -DNEOCORE_BUILD_TESTS=ON
cmake --build Build/wasm --target neocore neocore_time neocore_wasm
ctest --test-dir Build/wasm -R "^neocore_(time|wasm|compiler_error_cli|debug_compiler_error_cli)$" --output-on-failure
```

CTest starts separate Node processes in UTC and America/Los_Angeles to
check the local calendar and daylight saving time. Use the same commands
with a separate Debug build directory to check unoptimized builds.

Without pthreads the [default job executor](Jobs.md#embedding-and-migration)
and [HTTP transfers](API.md#http-and-asynchronous-requests) are unavailable.
The `jobs` and `http` console samples require threads. For a threaded host,
compile and link consistently with `-pthread` and arrange for worker threads
to run in the target environment. A host must also supply an HTTP transport.
The WebAssembly checks cover the core under Node.js. The [Unity package](Unity.md#supported-editors-and-players)
does not ship a WebGL player plug-in.

## Script output

Install `NeoCore::SetLogHandler(onPrint, onError)` before running scripts
in a windowed host. Both handlers take a `const char*`. The C equivalent
is `NcSetLogHandler(callback, userData, release)`. Its callback receives
the user data, an error flag, text and a byte length. One registration
serves the whole process. [Job workers can call it concurrently](Jobs.md#logging-from-workers).

For a script runtime error, `onError` receives the VM log once, including when
a host method calls back into the failing script. The failed call also returns
the error and its structured stack in `Result.error`. The VM saves the error
and releases the failed script frames before invoking the handler. If the
handler calls the same instance and that call fails too, the VM keeps the
original error and does not invoke the handler recursively for that failure.
See [Runtime diagnostics](RuntimeDiagnostics.md#runtime-errors).

Each [`print` call](API.md#language-intrinsics) sends one message. The callback
receives the value and any explicit suffix together, without an automatic
newline. It receives an empty message for `print("")`. Each embedded NUL
becomes U+FFFD so C strings retain the rest of the message. The C callback's
byte length includes the three UTF-8 bytes of each replacement.

After all scripts and workers have stopped, release the registration with
`NeoCore::SetLogHandler(nullptr, nullptr)` or
`NcSetLogHandler(NULL, NULL, NULL)`. Unity hosts can
[queue messages for the main thread](Unity.md#script-output).

## Programs, instances and values

A C++ host can create a runtime and compile scripts in a global object's
constructor, in `main()`, or in both. The destructor can compile and run
scripts even if the first compilation happened in `main()`. The shared
compiler tables remain available throughout process shutdown. Keep the
library and any host services used by the scripts alive through the last call.

Resetting or destroying an instance closes [its job pools](Jobs.md#embedding-and-migration)
before it releases its reference to the default executor. This also applies
when the instance belongs to a global object. An executing host callback must
return before a live worker can stop.

At Windows process exit, a DLL may receive control after the default worker
threads have already terminated. In that case the pool checks the thread
handles and skips waiting for those workers. Before unloading a DLL during
normal execution, release instances outside `DllMain` and let workers finish
before `FreeLibrary`. See [job shutdown](Jobs.md#embedding-and-migration),
the [global host tests](../Tests/neocore_global_runtime.cpp) and the
[Windows DLL tests](../Tests/neocore_global_dll.cpp).

Use a public `Runtime` when a host runs several script assets. Its `Compile` and
`LoadImage` methods create programs in one backend VM with one binding snapshot
and execution-context pool. Static `Program::Compile`/`LoadImage` are convenient
isolated entry points and create their own runtime; they are not the engine-wide
sharing path.

With [JIT enabled](Jit.md#load-and-execution), `Compile` and `LoadImage` prepare
every function before global initialization, including unused functions.
Check the load result and `HasJitFailure()` before starting a session.
Pass `debug = false` (the default) to `Runtime::Prepare` and `Runtime::Compile`
on a JIT runtime. Both reject debug requests before calling the module
loader. Use an interpreter runtime to prepare scripts for debugging.

For a scene or a group of scripts, use `Runtime::Prepare` on each distinct
source first. It prepares code (including JIT when enabled) without creating
a default instance or initializing globals. If any preparation fails, discard
the group before starting it. Then call `Program::CreateInstance` for each
owner and run those instances. The program returned by `Prepare` has no
default execution state. Use the explicit instances for calls, profiling
and host object bindings. Existing `Compile` and `LoadImage` callers still
get a default instance.

Prepared code is shared by all instances of that program. Calls and resumes
do not compile additional code.

`Runtime::Create` uses `CompileOptions.httpTransport` and the supplied bindings
to establish runtime-wide services. Pass module loaders, definitions and assembly
output options to each `Runtime::Compile` call; `Create`
does not retain them as compilation defaults. A runtime's transport cannot be
replaced by later compile/load options. Compilation, image generation and loading
fail while any instance in that runtime is executing; defer them until control
has returned to the host. A suspended instance does not prevent those operations.

`Runtime::Create` also fixes the Windows source path comparison policy for
that runtime, including breakpoints in programs loaded from images. The default
`CompileOptions.lowercasePaths = true` folds ASCII letters to lowercase.
Use this initialization for case-sensitive Windows folders.

```cpp
NeoCore::Error error;
NeoCore::CompileOptions options;
options.lowercasePaths = false;
auto runtime = NeoCore::Runtime::Create(error, options);
```

A filesystem host can use `NeoCore::NormalizeSourcePath(path, options.lowercasePaths)`
for entry paths, module source names and cache keys. Capture the same setting by
value in loader callbacks used by workers. On Windows the helper uses forward
slashes and normalizes drive letters. With folding disabled it preserves the
case of directories and filenames. On other systems it returns the input unchanged.
The engine keeps host-supplied virtual names and cache keys as provided.
The option does not change the filesystem or rewrite names in a saved image.

One program shares compiled code and metadata across independent instances.
Each instance owns globals, bound global object IDs and its pending execution.
Instances retain their program implementation even if the public Program object
is destroyed, and programs retain their runtime implementation. Program convenience
calls target its own default instance. All programs/instances of one runtime execute
serially on one host thread.

An instance exposes a host-facing `Id()` and non-owning `SetUserData`/`GetUserData`
context. During a binding callback, `HostCall::CallerInstance()` identifies the
caller even if the receiver is a different object or a shared service;
`InstanceUserData()` returns that caller's context. This is distinct from the
runtime-wide resolver context returned by `UserData()`.
Retain an instance ID for delayed events and resolve it with `Runtime::FindInstance`
at delivery time. A destroyed caller is not a valid event target. Keep the public
runtime wrapper available for this lookup; the returned instance pointer is borrowed.
`Reset` keeps the instance ID and host user data. It replaces script state and
invalidates captured closures, coroutines and HTTP requests. Cancel queued
events from the old state explicitly.

`Scalar` is the owning public boundary value despite its historical name. It
represents scalars, vectors, typed object IDs, collections, structs and function
values. `CreateValue(typeName, error)` creates a typed empty collection or a
struct with valid defaults; the overload taking fields constructs a struct with
explicit positional values. Types must belong to the compiled program's registry.
Collections retain shared identity; structs copy by value. Different programs
cannot exchange runtime-owned values, including programs in the same runtime.
Their types, function indices and captured execution state remain program-local.
Transfer plain values or reconstruct a destination-typed collection explicitly
when implementing a cross-program host API.

For [native handles](HostBindings.md#passing-native-handles-from-c), pass
`Scalar::Object("Mover", id)` directly when a function, exported global or
individual element or field expects a registered base of `Mover`. Reading
the value back preserves the ID and reports the destination's declared type.

Script [enums](StaticTyping.md#enums) cross the C++ scalar boundary as
`NeoCore::Scalar::Int(code)`. For example, pass `NeoCore::Scalar::Int(10)`
to an exported function with a `State` parameter. The script receives `State(10)`.
All signed 64-bit codes are preserved, including unnamed values. For a native
method with a [predefined enum input](HostBindings.md#predefined-enum-inputs),
pass the matching enum directly. Use `int(state)` for an ordinary integer input.

`At`, `KeyAt`, `Get`, `Set`, `Put`, `Append`, `Remove`, `Resize`, `Reserve`, `Clear`,
`Clone`, `Retain` and `SameStorage` expose checked host collection operations.
Invalid kinds, indices and values report failure. `Instance::ReadGlobal` and
`WriteGlobal` operate only on exported globals. Both are available as soon as
`CreateInstance` or `Reset` succeeds. Neither starts the script. An executing
or suspended instance rejects access until it stops.

A list such as `list<AsyncRequest>` can refer to state that belongs to one
instance. `Call`, `WriteGlobal` and host callback returns reject values that
contain a closure, coroutine or request from a different instance or from
before a reset. This check includes nested collections and struct fields.
When you use `Append`, `Set` or `Put` on a collection obtained from an instance,
any coroutine or request you insert must belong to that instance. A shared
collection can hold a live closure from another instance, but only its creator
can invoke it. The runtime checks host-created collections against the target
instance when you pass them to it.

Sharing an empty list is allowed. If one instance later adds a coroutine to
it, only that instance can resume, inspect or close the task. To restart work
after a reset, keep the input data and create a new task or request.

Use `Scalar::Clone()` to copy a list, map, set, array or compact array. As with
script `clone()`, the outer collection is independent. Struct elements and
nested structs copy by value. Nested collections still refer to the original
storage. Arrays keep their element width and constructor fill value.

`Scalar::Resize(count)` and script `resize(count)` use the same saved array
fill. Growing an `array32<int>(2, 23)` to four elements preserves the first
two values and sets each new element to 23. Overwriting elements, shrinking or
clearing the array leaves its saved fill intact. Arrays created with
`CreateValue` or decoded from JSON use the element type's default for growth,
including the identity quaternion for `array<Quaternion>`.

Use `Scalar::ReadArray(buffer, count, offset)` and `Scalar::WriteArray(buffer, count, offset)`
to copy a range of elements in a single host call. The offset defaults to zero.
Use `std::int64_t` and `double` for `array<int>` and `array<float>`, or `std::int32_t`
and `float` for the corresponding `array32` types. For `array<Vector3>`, use a buffer of
`NeoCore::Vector3ArrayElement` with a 16-byte stride. Count and offset are
measured in vectors. Read components with `X()`, `Y()` and `Z()`, and
assign a new `Vector3ArrayElement(x, y, z)` to change a point. The fourth lane
stays zero so each call can copy the entire slice at once. Writes preserve the
array size and leave other elements unchanged.

For `array<Vector2>` and `array<Vector4>`, pass a buffer of
`NeoCore::Vector2ArrayElement` or `NeoCore::Vector4ArrayElement` to `ReadArray`
or `WriteArray`. These are `std::array<float, 2>` in xy order (8 bytes)
and `std::array<float, 4>` in xyzw order (16 bytes), respectively.
Count and offset are in vectors. All components are copied.
Each buffer accepts only its matching vector array. Passing an
`array<Quaternion>` to either `Vector4ArrayElement` overload throws
`std::invalid_argument` before modifying the buffer or the array.
Quaternions use wxyz order. Use `At` and `Set` for individual rotations.
For example, given a nonempty `array<Quaternion>` called `rotations`,

```cpp
const float identity[] = {1, 0, 0, 0};
rotations.Set(0, NeoCore::Scalar::Vector(NeoCore::Scalar::Kind::Quaternion, identity));
const auto rotation = rotations.At(0);
const float w = rotation.asVector()[0];
```

A mismatched type, invalid range or null buffer with a nonzero count throws
`std::invalid_argument` before any elements are copied.

Use `Scalar::Retain()` for an owning reference to the same collection. Migrate
older calls to `Clone()` that relied on shared mutations to `Retain()`.
Both operations copy structs by value and preserve function identity. Neither
operation extends the lifetime of a closure's instance.

```cpp
// items is a non-null list<int> returned by the script.
auto copy = items.Clone();
auto alias = items.Retain();
copy.Append(NeoCore::Scalar::Int(7));   // Only copy grows.
alias.Append(NeoCore::Scalar::Int(8));  // Both items and alias see the change.
```

`Instance::Call(functionValue, args)` invokes a retained typed function. Named
functions belong to their program. Closures belong to their creating instance;
calling one in a peer instance or after reset fails, including through containers.
Host callbacks use `HostCall::Argument` and `ReturnValue` for aggregate values.
A method registered with `out` parameters writes them with `HostCall::Out*`; see
[HostBindings.md](HostBindings.md).

Event callbacks do not have to be exported. Register their signatures with
`HostSchema::AddEvent` and let the script pass the function value:

```cpp
void OnUpdate(float dt) { /* update script state */ }
this.AddEvent("OnUpdate", OnUpdate);
```

The compiler resolves the literal event name and checks the function signature.
Each event has a direct host binding ID, including when different event names use
different signatures. The registration adapter retains `Argument(1)`, the caller
instance ID and receiver object ID; delivery uses `Instance::Call(function, args)`
on that original caller. Calling `Call("OnUpdate", args)` instead still requires
an exported function. The host owns registration storage and must remove old
callbacks before reset, script replacement or destruction. See
[typed event registration](HostBindings.md#typed-event-registration).

### Keeping call inputs unchanged

Do not change or destroy the name, argument list or limits passed to `Call`
until it returns. The script can call host methods during that time, from
pending top-level code or from the requested function. If such a method edits
these objects, the call can run another function or use other values and still
succeed. It can also read released memory. NeoCore does not report this mistake.

Fixed names and temporary arguments, as in `Call("Update", {value})`, are safe.
Copy stored inputs that a host method can change:

```cpp
// Host methods called by the script can edit names and state.
const std::string name = names["update"];
const std::vector<NeoCore::Scalar> arguments = state;
const NeoCore::Result result = instance->Call(name, arguments);
```

The function value in `Call(function, args)` is an exception. The script may
register its handler again during the call, and the requested function still runs.

### Setting globals before the first run

`CreateInstance` and `Reset` finish global **variable initialization** in one
step before returning success. This step cannot suspend. It stores folded
constant values and type defaults, including defaults for variables whose
initializers call functions. No user function, host call or top-level statement
runs in this step. Set instance inputs before `Run` or the first `Call`.
For example, given this script

```nc
export int input = 7;
int Load() { sleep(0); return input + 1; }
export int result = Load();
```

a host can set `input` and inspect the initial `result` before `Load` runs.

```cpp
auto instance = program->CreateInstance(error);
if (!instance) throw std::runtime_error(error.message);
auto write = instance->WriteGlobal("input", NeoCore::Scalar::Int(42));
if (!write.ok()) throw std::runtime_error(write.error.message);
auto before = instance->ReadGlobal("result");  // 0
auto run = instance->Run();                    // Suspended in Load
if (run.suspended()) run = instance->Resume(); // sleep(0) yields once
if (!run.ok()) throw std::runtime_error(run.error.message);
auto after = instance->ReadGlobal("result");   // 43
```

The constant declaration of `input` never replays. A host write to `result`
would last until the dynamic initializer assigns its return value. Ordinary
assignments also run at their original positions. `Reset` restores 7 and 0.
The [script rules](ScriptAuthoring.md#global-variables-and-top-level-code)
apply equally to source and compiled images.

### Binding a native object to an instance

A host can declare `this` as a `GameObject` and bind a `Mover` ID with
`Instance::SetHostObject`. Set the ID before `Run` or the first `Call` if
top-level code reads it. The compiler uses `GameObject` for every access to
`this`. The resolver must accept a derived object when a base is requested.
Scripts can use `Mover mover = this as Mover;` and check for `null` before
calling a method specific to `Mover`.
See the [C++ hierarchy and resolver](HostBindings.md#native-inheritance-and-casts).

## Suspension and lifetime

**Top-level execution** is separate from [variable initialization](#setting-globals-before-the-first-run).
It runs dynamic initializers, ordinary statements and the script functions
they call in source order. In the example above, the call to `Load()` and the
assignment to `result` belong to this phase.

| Host operation | Scope of the host limits |
| --- | --- |
| `CreateInstance()` or `Reset()` | Variable initialization always finishes before success. |
| `Run()` | Starts pending top-level code without a host limit. |
| `Run(limits)` | Limits top-level code, including script calls made by that code. |
| `Call(name, args, limits)` or `Call(fn, args, limits)` | Limits the requested function only. A first call starts any pending top-level code without a host limit. |
| `Resume(0, budget)` | Continues the suspended execution with a new instruction budget and the original time slice. |

To limit both top-level code and the exported function, finish `Run(limits)`
before calling the export with its own limits. `Program::Run` uses the default instance.
For a frame-driven host, start once and keep the result between frames.

```cpp
NeoCore::ExecutionLimits limits;
limits.instructionBudget = 1000;
limits.timeoutMs = 2;
auto entry = instance->Run(limits);

// Call this once per later frame until entry finishes or fails.
auto advanceEntry = [&]() {
    if (entry.suspended())
        entry = instance->Resume(0, limits.instructionBudget);
    if (!entry.ok()) throw std::runtime_error(entry.error.message);
    return !entry.suspended();
};
```

- `timeoutMs` is a cooperative duration per slice. `-1` disables it, `0` yields
  at the first time check, and values below `-1` fail before execution.
  The VM checks time periodically and waits for native callbacks to return.
  [`JobPool.run`](Jobs.md) bounds the batch wait by the time left in the
  current `Run`, `Call` or `Resume` slice, even if the script omits the
  batch timeout. The VM checks time again after storing the batch results.
  If it yields, `Resume` continues after the call with unfinished entries
  marked `job timed out`. Input copying, result construction and thread
  scheduling can still delay the return to the host.
- `instructionBudget` counts VM instructions. Zero means no host instruction
  limit. Pass a budget on **each** `Resume` to keep limiting instructions.
  `Resume()` clears the previous instruction budget. The time interval starts
  again on each resume.
- The first limit reached yields `Suspended`, which still has `ok() == true`.
  Sleep, HTTP waits and debugger stops can suspend execution independently. Calling `Run`
  again while top-level code is suspended returns its status without advancing it.
  Use `Resume` to continue. A successful top-level run never repeats until reset.
- A suspended instance rejects `ReadGlobal` and `WriteGlobal` until it stops.
  A new `Call` fails without being queued. Another
  instance can run while the first is suspended. If a first `Call` started
  top-level execution and it suspended, the original function, arguments and
  function limits are retained. `Resume` starts that function once top-level
  execution succeeds. An explicit `Run` has no such pending function.
- A failed or cancelled top-level run leaves globals accessible once execution
  stops. `Run` and `Call` keep reporting the failure until `Reset`.

Each active or suspended execution and each script coroutine has a value
stack. A new stack starts with 128 eight-byte slots (1 KiB). It grows as
needed up to 51,200 slots (400 KiB) for all frames and their argument and
result windows together. Call records, heap objects and the host thread
stack are separate. A call that would exceed the slot limit reports
`call stack overflow` before entering the callee.

A host thread can have 64 synchronous reentries in addition to its initial
script execution, including calls across instances or runtimes. Ordinary
script recursion consumes VM slots only. See [synchronous reentry depth](HostBindings.md#synchronous-reentry-depth)
for native stack sizing and error handling.

The runtime reuses returned stacks at their current capacity. Call
`CollectGarbage(true)` after a burst of executions to release idle buffers.
A sleeping instance, a yielded coroutine or a debugger stop keeps its
stack and can still resume after collection. See [execution stack
storage](TypedStorage.md#execution-stack-growth).

Instances that share a runtime can take turns. If B fails while A is
suspended, `A.Resume()` can still finish normally. If A fails, its result
reports A's own error and stack. The error already returned to B stays valid.
The same isolation applies when a host callback in A calls B and handles its
failure. If a callback reenters A and the nested call fails, A ends at the
script line that called the host. A reports the first error and discards the
callback's return and `out` values. The same rule applies to [job
callbacks](Jobs.md#script-calls-from-job-callbacks) during module loading and
work submission.

A nested call that NeoCore refuses before execution counts as a failure too.
Handling the returned `Result` does not let the outer script continue. The
rule covers `Call`, `Run` and `Resume` on the instance that is executing the
callback:

- The export is missing, or the argument count or an argument type is wrong.
- The function value is null, or belongs to another program or instance.
- A limit or the resume delta time is invalid.
- The instance's top-level code has not finished.
- `Resume` targets an instance that is already executing.

Look up an optional handler with `Program::FindFunction` before calling it. A
missing name returns an error and leaves the script running:

```cpp
NeoCore::Error error;
const NeoCore::Scalar handler = program->FindFunction("OnHit", error);
if (error.ok()) call.CallScript(handler, {damage});
```

A refusal from a debugger stop notification does not end the stopped
execution. See [Host bindings](HostBindings.md#reentry-borrowing-and-execution-order).

An attached debugger can set a default instruction slice with
`Debugger::SetSliceBudget`. That slice lets the debugger service requests between
VM runs. Synchronous operations such as list sorting and regex matching may
finish within a run. An explicit host instruction budget on `Call` or `Resume`
takes precedence and enforces the usual restrictions on those operations.
A host timeout or instruction budget also prevents synchronous reentry
through [HostCall::CallScript](HostBindings.md). A debugger slice budget
alone permits the nested call.

A nested call cannot have limits of its own. If a callback calls the instance
that is executing it with `Call(name, args, limits)`, the outer call ends with
`time-limited execution is not allowed during synchronous native-to-script
calls`. Call without limits, or queue the event and dispatch it after the outer
call returns. Calls of another instance can have limits.

Resume a suspended instance before starting another call. `Cancel` abandons its
pending execution; `Reset` recreates its script state. Do not reset or destroy an
executing instance or access shared runtime state concurrently. Positive `sleep`
uses real elapsed milliseconds; the reserved Resume delta does not fast-forward
that timer. If the entire interval has elapsed, the next resume continues the
script even after more than 2,147,483,647 milliseconds. The mini-game sample
demonstrates frame/event dispatch and suspension.

### Collecting after a frame

Call `runtime->CollectGarbage()` once after all instances on that runtime
have finished updating. A program exposes the same operation on its shared
runtime. Choose one caller. Each call first advances graph and destruction
work, then returns eligible empty pool pages. Pages can become eligible on
idle frames, so schedule the call even when no script ran.

The VM automatically adjusts release work across frames. A host that knows its
remaining time in microseconds can use `CollectGarbageForFrame(availableMicros)`
in place of `CollectGarbage()` for extra releases and a work report. With no
time hint, `CollectGarbageForFrame()` reports the same ordinary work and skips
the extra batches. See the [two mini game loops](GarbageCollection.md#two-sample-frame-loops).
See [adaptive release](GarbageCollection.md#adaptive-release).
If the live allocation count keeps rising and the same queue keeps growing
beyond its ordinary allowance, the VM can run one
[emergency collection](GarbageCollection.md#emergency-collection)
between frame calls. It runs synchronously after the outermost script call,
can exceed the frame time hint and preserves the learned work allowances.
Read `GetCollectionStats().emergencyCollections` for the cumulative count.
`SetEmptyPageHoldSeconds` and
`SetTrimPagesPerCall` control page return. Enable `SetDeferredDestruction(true)`
only if the host calls the collector regularly and can delay resource release.
When releases and cycle scans alternate, the [cycle collector](GarbageCollection.md#6-resumable-graph-traversal)
includes candidates that arrived on the release turn in its next estimate.
Keep calling either ordinary API once per frame, including idle frames.
At scene unload, release host subscriptions, retained values and instances
before calling `runtime->CollectGarbage(true)`. Forced cleanup preserves live
owners in other programs.

Under memory pressure the collector retries smaller groups of candidates.
If even one root needs more traversal space than is available, the C++
collection calls can throw `std::bad_alloc`. Release host memory before
retrying. See [collection under memory pressure](GarbageCollection.md#collection-under-memory-pressure)
for a recovery example.

`CollectGarbage()` returns `void`. Read `GetCollectionStats().HasPendingWork()` for
unfinished object work and `GetCollectionStats().lastTrimmedBytes` for bytes
of pool pages returned by the latest call. `GetObjectStats()` reports created,
destroyed and pending objects by kind for the shared VM. Typed records with
no owned fields return synchronously on their last release even in deferred
mode. `GetAllocationStats()` reports process-wide totals. Its `poolBytes` includes execution context pages and
allocated stack buffers, including idle buffers retained for reuse.
The `stringIdleBytes` field
counts heap buffer capacity retained by idle string nodes at the last statistics
update for each runtime. It excludes inline storage and pool pages. Reusing a
node or releasing its page removes its contribution.
See the [object counters](GarbageCollection.md#object-counts-by-kind) and
[migration and scheduling guide](GarbageCollection.md).

### Running out of memory

When a script can no longer allocate, its call fails with `out of memory` and
the host keeps running. A worker job reports the error in
[its result](Jobs.md), and the pool can run the next job.

If a script called through `HostCall::CallScript` runs out of memory, the
outer call fails too. The VM releases its references to the nested arguments
and closure. Reset the affected instance before running it again.

On Windows the VM reports this error while about 4 MB is still available.
Raising an exception there can need new stack pages, and the process ends if
Windows cannot provide them. The VM therefore asks Windows how much memory is
left before it extends script data. This covers the system limit and the
memory limits of the job object that the process belongs to directly. The
process can still end in two cases:

- An outer job object limits the memory, and the process belongs to a job
  object nested in it. The VM does not see the outer limit.
- Other code in the process takes the remaining memory first.

## Compile-time definitions

`CompileOptions.defines` accepts named `CompileDefine` records with Identifier,
Int, Float, String, Bool or Null kinds and their literal spelling. Definitions
replace identifier tokens before module resolution and static checking; comments
and string contents are untouched. An identifier replacement is expanded once,
not recursively. Signed numeric definitions remain one expression. Duplicate or
reserved names, invalid literals and out-of-range int64 or binary64 values are
rejected even when unused. A `Float` definition accepts a decimal integer
spelling such as `2` as `2.0`. It follows the [float literal rules](ScriptAuthoring.md#numeric-literals)
in every host locale. An overflow diagnostic names the definition.
The one-off vector is validated and indexed again for each compilation.
All modules in the same compilation share that index. Diagnostics retain the original use location.
String definitions must be representable as source literals; embedded NUL,
`\0`, `\u0000` and unpaired Unicode surrogates are rejected. Runtime host strings
remain separate length-aware values.

```cpp
NeoCore::CompileOptions options;
options.defines.push_back(NeoCore::CompileDefine(
    "MAX_ITEMS", NeoCore::CompileDefineKind::Int, "256"));
```

### Reusing constants and enum types

For repeated compilation, call `PrepareSymbols` once during host initialization.
It validates the inputs, indexes names and enum members, and prepares the literal
tokens. The returned immutable table owns its data. Check the result before use.
The input lists can be destroyed after preparation.

```cpp
std::string problem;
auto symbols = NeoCore::PrepareSymbols(
    {{"MAX_ITEMS", NeoCore::CompileDefineKind::Int, "256"}},
    {{"KeyCode", {{"None", 0}, {"Enter", 13}, {"Space", 32}}}}, problem);
if (!symbols) throw std::runtime_error(problem);

NeoCore::CompileOptions options;
options.symbols = symbols;
NeoCore::Error error;
auto runtime = NeoCore::Runtime::Create(error);
if (!runtime) throw std::runtime_error(error.message);
auto program = runtime->Compile(
    "export int Read(){return MAX_ITEMS + int(KeyCode.Space);}",
    error, "example.nc", false, options);
if (!program) throw std::runtime_error(error.message);
```

Pass the same options or share `symbols` with other options. Use either
`options.symbols` or nonempty `options.defines` for each compile. Combining them
is an error. Publishing a new table for future compiles leaves existing programs
unchanged. No global cache or table identity based on a caller's vector address
is used.

The bundler looks up identifiers directly in the table while tokenizing the
entry and imports. A miss requires no temporary string and no per-definition
work. A hit uses the literal's token spans or adds the referenced enum to the
program's type registry. Enum members share immutable metadata. An ordinary
program does not retain the full table. A program that can compile job modules
later keeps a shared reference for those compilations.

Predefined enum names are available without an import. They follow the
[script enum rules](StaticTyping.md#enums). Register [typed enum signatures](HostBindings.md#predefined-enum-inputs)
with `ImportHostEnum` and verify the completed schema with `ValidateHostSymbols`.
[Host schema versions 4 and 5](HeadlessHost.md) carry those types to the console
and language service. Enums used in host signatures belong to the schema and
image contract even if the current script omits those calls.

The entry module and its imports share one set of definitions. `CompileImage`
stores their resolved values. Rebuild the image to change those values.

`jobs.open` compiles [worker modules and their imports](Jobs.md#worker-compile-definitions)
separately. For a saved image, pass the worker's `moduleLoader` to `LoadImage`.
If the worker needs definitions, pass them in `defines` or `symbols` on that
same call. Different definitions are allowed and affect only the later worker
compilation. A missing definition used by a worker is reported when the pool opens.

## Modules, HTTP and serialized programs

Pass UTF-8 to the source and image compilers, including the source returned
by a module loader. A leading UTF-8 BOM is optional. Exclude the terminating
NUL when passing a source length. A raw NUL anywhere in the supplied bytes
stops compilation, including in comments. For NUL and malformed UTF-8 errors,
`Error::sourceName`, `line` and `column` refer to the original input file.
See [source encoding](StaticTyping.md#source-encoding) for the column rules.

Hosts can supply a module loader for script worker pools and share their thread scheduler through `CompileOptions::jobExecutor`. See [parallel jobs](Jobs.md#embedding-and-migration).

`CompileOptions.moduleLoader` supplies `.nc` module source and canonical names.
Before the first loader call, `Compile`, `Runtime::Prepare` and `CompileImage`
copy the entry text and file name. For example, a loader can append imports
to the same `std::vector<ModuleSource>` that supplied the entry file.

```cpp
// files[0] holds the entry. options.moduleLoader appends imported files.
auto program = NeoCore::Program::Compile(
    files[0].source, error, files[0].sourceName, false, options);
```

If the vector reallocates, reacquire any references to its elements in your
own code. NeoCore keeps the original entry name for entry diagnostics, loader
exceptions and compiled images. Errors in an imported module still use the
module's own source name.

To read a shared dependency only once per compilation, also supply `moduleCacheKey(name, importer)`.
Equal nonempty keys must resolve to the same source and canonical name within that compilation.
A loader with a single, stable search root can return `name`. Relative or virtual loaders
must include the resolution context or return an empty key to invoke the loader for that import.
The console keys imports by directory and module name by default. With
`--lib-path`, one directory serves the whole compilation, so the module name
alone identifies the request. The
[fixed single-path rule](StaticTyping.md#script-modules) forbids retrying a
different directory on failure. Each new compilation reads current sources again. Without a key, the loader is called on every import as before.

`CompileOptions.httpTransport` supplies the cancellable HTTP/HTTPS implementation
when creating the runtime. The isolated `Program::Compile`/`LoadImage` helpers
forward that option to their private runtime.

Script headers have already passed the [name and value checks](API.md#http-and-asynchronous-requests)
when `IHttpTransport::Send` starts. Apply the same checks to headers added by
the host and enforce any field or encoding restrictions of the HTTP library.

One HTTP thread per runtime calls `IHttpTransport::Send` serially across all
its instances. A transport shared by separate runtimes can receive concurrent
calls. The VM uses a monotonic clock from submission and skips requests that
expire in the queue. `HttpRequest::timeoutMs` is the **remaining** transfer
budget in milliseconds, rounded up, or `-1` for unlimited. Apply that budget
to the transfer. A script can stop waiting before `Send` returns. See the
[wait and callback rules](API.md#http-and-asynchronous-requests).

Even an unlimited `Run`, `Call` or `Resume` can return `Suspended` at an HTTP
`wait()`. Hosts that previously assumed a single call would finish should
retain the instance and call `Resume` once per frame while suspended.
The VM checks for completion or expiration and returns control if the request
is still pending. Only the original request deadline governs the transfer.
Cancelling a suspended invocation drops its continuation and leaves the
submitted request with its instance. Resetting the instance discards its old callbacks.

To keep calling `Update` on that instance during the transfer, have the script
submit the request once and [poll each frame](API.md#processing-responses-each-frame).
The callbacks run on the thread executing the script, outside the HTTP lock.
If a callback suspends, resume it before dispatching the next event.

Set `HttpResponse::success` to indicate whether the transfer succeeded.
Set `HttpResponse::statusCode` to the HTTP code received from the server,
or leave it at zero when unavailable. A complete 404 response carries
`success = true`, `statusCode = 404` and the response body. A failed transfer
can still report a code received before the failure. The VM publishes the
code with the completed result, so `request.status_code()` is safe to call
inside the script callback. Rebuild C++ transports against the updated
[response type](../NeoSource/NeoHttp.h).

During runtime shutdown the VM signals cancellation to the active transport
and waits for its thread to exit.
Implementations of `IHttpTransport::Send` should poll `request.IsCancelled()`
during blocking work and return promptly. The VM discards queued requests and
releases their callbacks without running them. See [request cleanup](GarbageCollection.md#http-request-cleanup).

The core does not automatically link sockets or an HTTP library. The native
console can link libcurl; other hosts explicitly install their transport.

Use `Runtime::CompileImage` or `Program::CompileImage` to generate an image
directly from source. Use `Compile` to get an executable program. Programs
retain their executable representation without a second copy of the original
bytecode and have no save operation. Keep the generated bytes if the host
needs to distribute them or load them again.

`LoadImage` requires container version 7 and backend bytecode `0189`.
A version mismatch identifies the container or bytecode, its version and
the version the library expects. Recompile earlier cached assets, including
version 7 images with `0188`.
The limit of 4,294,967,295 bytes covers the whole container including type
information, exports, host schema, code, constants and debug data. Large
images require a 64-bit process with memory for the image and the VM's
working data. The input bytes may be released once `LoadImage` returns.

A regular image retains the source file list for `GetSourceFiles` and the module
name mappings used by diagnostics and profiling. Debug images keep variable
symbols, helper mappings and file-relative line numbers. Each debug scope
stores its variable name so declarations can share a slot across disjoint
lifetimes. Both modes translate compile errors and warnings before releasing
the column mappings.

Each instruction's debug location uses a 16-bit file ID and a 16-bit line
within that file. Line 65,535 denotes an unknown line. Lambdas and host
property writes still work when the combined source exceeds 65,535 lines.
The image maps them through the source table for all modules so that
diagnostics report the line within the original file.

If recording a local variable's debug scope runs out of memory, `Compile`
and `CompileImage` discard the incomplete compilation. The compiler reports
`compiler memory allocation failed` when it can allocate the diagnostic.
If that allocation also fails, `std::bad_alloc` can reach the caller.

The loader checks the exported globals against their storage slots and
restores which values use a shared cell. Host reads and writes can therefore
use the global declaration directly. Enum entries include member names and
signed 64-bit codes. `LoadImage` requires the same host schema and registration
order. Images with the former `target` metadata fail to load. Remove the
declaration, [cast the host global](ScriptAuthoring.md#native-classes-and-casts)
and recompile the script. Other version 7 images keep their existing format.
Reattach callbacks, resolvers, transports and current object IDs through
options or bindings. Live pointers are never serialized. The image checksum
detects corruption and provides no cryptographic authentication. The
[host schema JSON version](HeadlessHost.md) is independent of the container.

[JSON.md](JSON.md) describes typed JSON conversion.
[Unity.md](Unity.md) describes the C ABI and managed wrappers.
[Vector arguments and results](native-vector-api.md) shows the C++, C and
Unity accessors and component order for each type.
The [mini-game host](../Samples/neocore/minigame/README.md) is the complete
shared-program, multiple-instance example.

## Embedded debugging

Include [NeoCoreDebugger.h](../NeoSource/NeoCoreDebugger.h) and use the debugger
owned by `Runtime::GetDebugger()`. Compile programs with debug information, attach
the instance with `Attach`, and install breakpoints using `DebugLocation` source
names and one-based lines. `GetSourceFiles` and `GetExecutableLocations` discover
the valid locations for a program, including imported modules. A line number
always counts from the start of its own source file, and the total number of
lines in a program is not limited. Debug information keeps line numbers for
lines 1 to 65,534 of each source file and supports 65,536 source files. A
location in later code has the correct `sourceName` and the line
`NeoCore::DebugLineUnknown` (65,535), which means "line 65,535 of this file or
later". This applies to `Error::line`, `RuntimeStackFrame::line`,
`DebugLocation::line` and `ProfileEntry::line`; error text prints such a line
as `?`. Those lines are not listed by `GetExecutableLocations`, a breakpoint
requested there is accepted but never stops, and stepping treats the whole
range as one line. `Program::CompileWarnings()` lists each source file that has
code past the limit, at the first such line; it is empty for a program loaded
from an image.

When debug information is enabled, a function that only returns a global
variable retains its call. Step Into can enter the function and a breakpoint
can stop on the return statement.

A host can replace breakpoints with `Debugger::SetBreakpoints` after `Run`,
`Call` or `Resume` returns to the host, even when the instance is suspended
by a slice budget or `sleep`. Pass the full list for that instance, including
breakpoints in other files. The call is rejected while the instance is executing.
The console adapter combines the per-file DAP requests into this list.

`IDebugListener::OnStopped` identifies the actual instance and its stop reason.
`GetLocation`, `GetStackTrace`, `GetFrameVariables` and `GetVariable` return
owning snapshots. At a breakpoint, step or pause, `GetStackTrace` returns
up to 64 visible frames, innermost first. It skips compiler-generated helpers
before counting frames. User functions, lambda bodies and top-level code
remain visible. Use the `frameId` from the current stop for Locals and Watch.
An [exception snapshot](RuntimeDiagnostics.md) keeps both ends of a deep stack.

`GetFrameVariables` lists only the selected frame's locals,
arguments and captures. These use `DebugVariableScope::Local` or `Argument`.
A global returned by `GetVariable` uses `Global`. Nested fields, components
and elements use `Child`. For a variable
with declaration metadata, `symbolId` identifies its declaration within the
program. Combine it with the instance and frame when comparing stops. Zero
means no declaration ID. Within the snapshot limits, vectors and quaternions
expose float children in constructor order. Vectors use `x`, `y`, `z`, `w` up to
their dimension. A `Quaternion` uses `w`, `x`, `y`, `z`, so the first child of
the identity rotation `(1, 0, 0, 0)` is `w = 1`.
Rebuild C++ consumers with the updated headers and library together.

Local variables follow the lexical scope of the selected frame's instruction.
When a block shadows a name, Watch and Locals show the inner variable after its
initializer finishes and the outer variable again after the block ends. Locals
declared in a function body stay visible while execution is stopped on the
closing brace of a function that ends without an explicit `return`.

To implement Watch or hover, call `GetVariable` with a single source name.

```cpp
NeoCore::DebugVariable value;
if (debugger->GetVariable(*instance, frameId, "score", value))
    std::cout << value.type << " " << value.value << '\n';
```

The debugger checks the selected frame's local declarations first, including
arguments, captures and locals omitted from a full Locals list. If none match,
it looks up the name in that frame's module. Selecting a caller changes the
module used for lookup. A request reads one global without adding it to Locals.
The debugger builds a per-module name index when compiling with debug information
or loading a debug image. Ordinary stops do not enumerate or copy module globals.
This read-only operation also works for private globals and does not run script
code. An unknown name, an invalid frame or a running instance returns `false`.

After a fault, only the locals, arguments and captures saved in the exception
snapshot are available. `GetVariable` returns `false` for globals because the
host may have changed them since the fault. Saved debug images retain lexical
scopes and global declaration locations. Recompile older images that lack
module information to enable module-specific global lookup.

When a chain of struct collection calls spans several lines, the debugger
uses the source location of each `concat`, `clone` or `values` call. A
breakpoint can stop at each call, and a null argument to the second
`concat` is reported on that call's line.

String values and string map keys use quoted script literals with escapes.
A null reference displays as the unquoted word `null`. The `children` of a
function value describe its captures with the same names and types as locals.
Internal storage cells use no additional snapshot depth or nodes. A vector
captured by a function exposes its named float components even at the
collection depth limit. Each component costs one node. If the remaining
budget cannot fit all components, the vector keeps its text and has no
children. Captured collections still obey the depth limit, and a script
list with one element still displays as a list.
Set children follow iteration order within the snapshot and array summaries
show the declared element type. A shallower reference can expand a collection
or closure again, even when only its children reached the depth limit. References
at the same or greater depth display `[shared]` after expansion.

Each frame's local snapshot allows 1,024 value nodes and 64 KiB of text for
string values and string map keys. Each requested global has its own limits
of the same size. The debugger reserves space for visible locals, arguments
and captures before expanding children. It reads scalar values,
including strings, first. Collections, structs, closures and vectors share the
remaining space. The debugger redistributes unused nodes and text among
values that ran short. It keeps complete values intact, including nested
lists and map keys. If expanding an earlier value reveals a shared
reference, the debugger updates the affected entries in display order.

Inside a struct, the debugger reserves one node per visible field in
declaration order, up to 64 fields and the available nodes. It reads
scalar fields, including strings, before dividing the remaining nodes and
text among expandable fields. For example, if a large board precedes a
score and a player name, the board shows which items were omitted and
the score and name stay visible. Nested structs use the space assigned
to them. The same rules apply to saved exception snapshots.

Exactly 1,024 visible local declarations fit as summaries or scalar values. With more,
the first 1,023 appear and the last entry has name `...`, type `omitted`,
scope `Child` and no declaration ID. Its value gives the count, for example
`4 more variables` for 1,027 variables. Hidden compiler slots and shadowed
declarations do not count. Child omission notices do not consume value nodes.

Variable and capture names retain their symbol identities when the text budget
runs out. If the node or item limit cuts a capture list short, its final entry
reports the number of omitted captures. When a map key
uses the last available node, its value displays as `<snapshot limit>` with
type `unavailable`. Truncated string keys carry an ordinal outside the quotes,
such as `["..."] #2`, so two shortened labels remain distinct within the map.
The debugger restores original module function names before applying the
4,096-byte display limit. A shortened name ends in `...`.

Breakpoints, stepping and `GetExecutableLocations` skip compiler-generated
helpers. A line shared by a helper and a user instruction remains executable.
For example, a breakpoint on `fn()->int f = fn()->int { return a; };`
stops at the declaration and again each time `f` runs. The factory that
creates the closure adds no stop. A pause requested inside a helper waits
for the next user instruction. Runtime errors retain their source locations.

When an `if` branch skips later alternatives, the debugger can stop on the
closing brace of the branch that ran. On a shared `} else if (...) {` line this
stop can occur even though the next condition is skipped. Put the closing
brace on its own line to break only when the next condition runs. Without
braces, the jump belongs to the single statement and adds no stop.

A braced `foreach` can stop on its closing brace after the loop finishes,
including an empty loop or an exit through `break`. Without braces, the
cleanup belongs to the loop header. It adds no stop on the header or the
body. Saved debug images preserve these rules. Recompile older images to
update their source locations.

A breakpoint on `switch` stops before evaluating the selector. When the first
selector instruction belongs to a different line, both lines accept breakpoints.
Execution stops at the keyword first, then at the instruction. Runtime errors
report the selector's own location. Saved debug images retain both positions.
Recompile older images to obtain the extra stop. Dispatch does not return to
the keyword after evaluating the selector. Generated case exits and the final
implicit global return introduce no extra stops.

`StepOut` stops at the first executable location in the caller after the
call. If the same source line still has work, the stop reason is `Step`
even when the debugger already stopped at a breakpoint there. For example,
after stepping out of `inner` in `outer(inner(1))`, use `StepInto` to enter
`outer`. A completed line advances to the next executable location.
`Continue` and `StepOver` still skip repeated stops on the same visit to a line.

A step belongs to the current execution. If `StepInto` on the last statement
finishes an exported function, the next host call runs normally. A breakpoint
or an explicit `Pause` can still stop it. A suspension for an instruction
budget keeps the step pending across `Resume` until the next eligible location.

At the closing brace or explicit `return` of a coroutine entry function,
`StepOver` stops at the next executable location in the code that last
resumed the coroutine. At `yield`, `StepOver` waits for the same coroutine
to resume.

When a coroutine entry function yields or finishes, `StepOut` stops at the
first executable location in the code that actually resumes. For example,
if the main script resumes a parent that resumes a child, and the child calls
`coroutine.close(parent)` after the step request, the stop is back in the
main script. Closing several waiting ancestors follows the same rule.

A `StepOut` requested inside a nested function waits for that function to
return, even if it yields and other coroutines run in between.

If a descendant closes the waiting coroutine where `StepOut` or `StepOver`
was requested, the debugger follows that coroutine's own caller. For example,
if `Run` resumes `Parent` and `Parent` resumes `Child`, either command on the
`coroutine.resume(child)` line in `Parent` stops in `Run` after
`coroutine.resume(parent)` when `Child` closes `Parent`. If that caller is
also closed, the step moves up to its next surviving caller. Descendants
can still hit explicit breakpoints while they finish.

If the suspended coroutine is discarded, a new coroutine cannot inherit its
pending `StepOver` or `StepOut`. Explicit breakpoints in other coroutines
remain active.

Only attached instances stop on exceptions, even when their breakpoint list
is empty. Calling `GetDebugger()` or attaching another instance leaves normal
error handling unchanged. A host can dispatch later handlers after one
handler fails, both before and after `Detach`. The outer call still reports
the first error from a failed nested script.

An exception snapshot is read-only; it does not turn a failed execution into a
resumable one. A new execution, cancellation, reset or detach clears that snapshot.
During `OnStopped`, inspect snapshots and return to the host loop. `Run`,
`Call` and `Resume` reject reentry into that runtime from the listener.

`Debugger::Detach` ignores requests while the target instance is executing,
including inside `OnStopped`. The instance stays attached and the request is
not queued. To detach at a breakpoint, wait for `Run`, `Call` or `Resume` to
return a suspended result, then call `Detach` followed by `Instance::Resume`.
The pending execution continues from the stop with its return value intact.
After an exception, detach once the failed result reaches the host. There is
no execution to resume in that case.

`Continue`, `StepInto`, `StepOver`, `StepOut` and `Pause` configure the next stop
mode. They do not execute bytecode. Keep execution in `Instance::Run`, `Call` and
`Resume` so that typed pending calls, return values and errors remain intact.
`SetSliceBudget` supplies the attached instance's default cooperative budget for
`Run`, `Call` and `Resume`. A nonzero budget passed to `Call` or `Resume` overrides
that default; zero inherits it. Detaching clears the debugger budget. A native
callback must still return before the VM can stop. Call the debugger on the
runtime's owning thread.

The listener is borrowed and must outlive its registration. Clear it before
destroying the listener. Reset or destruction detaches the instance and invalidates
its debug snapshot; reattach after reset if debugging should continue. Debugger
attachment does not retain an instance or permit destroying one during execution.
The console DAP adapter uses this same public typed boundary.

This complete example pauses in an exported function, reads its source location,
then finishes the same pending call through the typed instance API:

```cpp
#include "NeoCoreDebugger.h"
#include <iostream>
#include <stdexcept>

int main()
{
    NeoCore::Error error;
    auto runtime = NeoCore::Runtime::Create(error);
    if (!runtime) throw std::runtime_error(error.message);
    auto program = runtime->Compile(
        "export int Update() {\n"
        "    int value = 1;\n"
        "    return value + 1;\n"
        "}\n", error, "debug-example.nc", true);
    if (!program) throw std::runtime_error(error.message);
    auto instance = program->CreateInstance(error);
    if (!instance) throw std::runtime_error(error.message);
    NeoCore::Debugger* debugger = runtime->GetDebugger();
    if (!debugger->Attach(*instance, error))
        throw std::runtime_error(error.message);
    NeoCore::DebugLocation breakpoint;
    breakpoint.sourceName = "debug-example.nc";
    breakpoint.line = 3;
    if (!debugger->SetBreakpoints(*instance, {breakpoint}, error))
        throw std::runtime_error(error.message);

    NeoCore::Result result = instance->Call("Update");
    if (!result.ok()) throw std::runtime_error(result.error.message);
    NeoCore::DebugLocation stopped;
    if (!result.suspended() || !debugger->GetLocation(*instance, stopped))
        throw std::runtime_error("expected a breakpoint stop");
    std::cout << stopped.sourceName << ':' << stopped.line << '\n';
    if (!debugger->SetBreakpoints(*instance, {}, error))
        throw std::runtime_error(error.message);
    if (!debugger->Continue(*instance))
        throw std::runtime_error("could not continue the paused instance");
    result = instance->Resume();
    if (!result.ok() || result.suspended())
        throw std::runtime_error("debugged call did not complete: " + result.error.message);
    std::cout << result.value.asInt() << '\n';
    debugger->Detach(*instance);
}
```
