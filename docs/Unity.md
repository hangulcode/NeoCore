# NeoCore in Unity

Start with the [Unity overview](../Unity/README.md). Use the typed [Unity package](../Unity/com.neocore.unity) and
[bridge build instructions](../Unity/NeoCore/README.md). Scripts use `.nc`.
The [source importer](../Unity/com.neocore.unity/Editor/NeoCoreSourceImporter.cs)
checks the original bytes before creating a `TextAsset`. The managed wrappers
and native plugin compile the text through the static NeoCore frontend.
The former NeoScript plugin is a separate product.

## Supported editors and players

The [plugin importer](../Unity/com.neocore.unity/Editor/NeoCorePluginImporter.cs)
enables the Windows x64 DLL for the Windows x64 Editor and player. The
package also has player build scripts for Android (ARM64, ARMv7 and x86-64)
and iOS (device). Install the matching binary before calling NeoCore.

The package does not configure a native plugin for the macOS or Linux
Editor or standalone player. Building the iOS archive on a Mac supplies the
device library only. Play Mode on that Mac still needs a macOS library
and matching Unity import settings.

The package does not include a Unity WebGL player plug-in. The
[Emscripten build](Embedding.md#webassembly-with-emscripten) covers the
standalone core and Node.js tests. It does not configure Unity's plug-in
importer or managed imports for WebGL.

## Script output

To route `print` and runtime errors to the Unity Console, install one
process-wide sink before starting the scripts. Each [`print` call](Embedding.md#script-output)
sends one message, including any explicit suffix. Embedded NUL characters
appear as U+FFFD. A job can invoke either delegate on a worker thread.
This example keeps Unity calls in `Update`.

```csharp
using System.Collections.Concurrent;
using UnityEngine;
using Log = NeoCore.Unity.Diagnostics;

public sealed class ScriptOutput : MonoBehaviour
{
    readonly ConcurrentQueue<string> lines = new ConcurrentQueue<string>();
    readonly ConcurrentQueue<string> errors = new ConcurrentQueue<string>();

    void Awake() => Log.SetLogSink(lines.Enqueue, errors.Enqueue);

    void Update()
    {
        while (lines.TryDequeue(out var line)) Debug.Log(line);
        while (errors.TryDequeue(out var error)) Debug.LogError(error);
    }
}
```

Keep a single owner for the sink. After stopping scripts and closing job
pools, call `NeoCore.Unity.Diagnostics.ClearLogSink()` before destroying
the owner. Separate queues preserve order within each channel only.

## Importing scripts

Save `.nc` files as UTF-8 with or without a leading UTF-8 BOM. Convert
CP949, UTF-16 and UTF-32 files to UTF-8 before importing. The importer
removes the leading UTF-8 BOM and preserves the rest of the text, including
line endings and any literal U+FFFD character.

An invalid UTF-8 sequence or a NUL byte stops the import before the importer
registers an asset. The error includes the path, line and byte column of the
first problem, following the [compiler's rules](StaticTyping.md#source-encoding).
A comment is subject to the same checks as a string literal. Correct the
source file and save it again to trigger a new import. Importer version 2
asks Unity to reimport files previously processed by version 1.

### Choosing debug information

The C# methods `Program.Compile`, `CompileImage` and `CompileImageToStream`
default to `debug: true`. This retains source locations for runtime errors
and keeps calls visible for debugging. It can increase image size and
execution cost. The equivalent C++ compile calls default to `false`.

```csharp
byte[] image = NeoCore.Unity.Program.CompileImage(
    source, "scene.nc", debug: UnityEngine.Debug.isDebugBuild);
```

Pass `debug: true` explicitly to retain runtime line numbers in a release
player. For precompiled scripts, choose the setting when creating the image.

### Compiling C# strings

`Program.Compile`, `CompileImage` and `CompileImageToStream` reject unpaired
UTF-16 surrogates in C# source strings, including text returned by
`SetModuleLoader`. An `InvalidOperationException` identifies the affected
file, one-based line and one-based UTF-8 byte column. An imported module's
location appears in the loader error at the import site. A leading BOM
does not count toward the column. A rejected source writes no image bytes.

An unpaired surrogate in a source name, a compile-time definition name or
value, or a `MethodDefaults` expression raises `ArgumentException`. Its
zero-based UTF-16 index refers to the original C# string, before quoting
and escaping a `DefineString` value. Valid surrogate pairs and a literal
U+FFFD pass through unchanged. Runtime string arguments and results keep
their existing conversion rules.

## Setting script inputs

After `program.CreateInstance()` or `instance.Reset()`, use `ReadGlobal` and
`WriteGlobal` to inspect or set exported variables before `Run()`. Accessing
globals does not start execution. A constant declaration preserves a host
override. A dynamic initializer starts with the type default and writes its
result when execution reaches it. For example, `export int x = 7;` keeps a
host write of 42, while `export int y = Load();` starts at zero and later
takes the result of `Load()`.

A list literal is a dynamic initializer. For `export list<int> values=[3,5];`,
`instance.ReadGlobal("values").Kind` is `ScalarKind.Null` immediately after
creation or reset. Run the top-level code with `Run()` or the first `Call()`
and handle any suspension with `Resume()` before accessing the elements.
A retained list from before reset keeps its own contents. The next execution
creates a new list. See the [execution rules](Embedding.md#setting-globals-before-the-first-run).
Regenerate cached bytecode with the matching 0189 native plugin.

## Limiting top-level execution

A successful `CreateInstance()` or `Reset()` finishes global variable
initialization without suspension. To spread top-level statements and
dynamic initializers across frames, start `RunLimited` once. In a Unity
coroutine, yield a frame between slices.

```csharp
Result entry = instance.RunLimited(2, 1000);
while (entry.Status == ExecutionStatus.Suspended)
{
    yield return null;
    entry = instance.Resume(0, 1000);
}
entry.RequireCompleted();
// The instance can now accept calls from the host.
```

`RunLimited(timeoutMs, instructionBudget)` uses the same cooperative
[limits](Embedding.md#suspension-and-lifetime) as `CallLimited`. A timeout
of `-1` disables the time limit. Zero yields at the first time check.
The time slice renews on each resume. Supply the instruction budget on
every `Resume` because zero, the default, removes the host instruction limit.

`CallLimited` limits only the requested function. If it is the first call,
any pending top-level code runs without a host limit. To limit that work,
complete `RunLimited` first. A new call during suspension fails without
being queued. When a first call itself suspends in top-level code, `Resume`
starts the retained function after that code completes. Do not retry it.

## Export a host schema for VS Code

A script can use `GameObject.Position` when your project registers the global
`GameObject` and its `Position` property. VS Code runs its own compiler process.
Export those same registrations so the editor can check the script and offer
member completion before entering Play Mode.

Call `options.ExportSchema(path)` after registering the host types, globals,
members and compile defines, while the `CompileOptions` object is still alive.
For example, put this method in an editor class under `Assets/Editor` and replace
`CreateProjectOptions()` with the registration function used by your project.

```csharp
[UnityEditor.MenuItem("Tools/NeoCore/Export host schema")]
static void ExportHostSchema()
{
    using (var options = CreateProjectOptions())
    {
        string root = System.IO.Path.GetDirectoryName(UnityEngine.Application.dataPath);
        options.ExportSchema(System.IO.Path.Combine(root, "host.json"));
    }
}
```

With the Unity project root open in VS Code, add this setting to
`.vscode/settings.json`.

```json
{
    "neoCore.hostSchema": "host.json"
}
```

The same file works in a build check run from the project root.

```sh
neocore --host host.json --check Assets/Scripts/actor.nc
```

Export again when registrations or compile defines change. If the file path
stays the same, run **NeoCore: Restart Language Server** and start a new
debug session. Export is explicit and does no work during normal execution.
The directory must exist. The writer validates the schema before opening
the file. If the native writer runs out of memory while encoding the schema,
`ExportSchema` raises `InvalidOperationException` and the existing file stays
intact. Invalid registrations and file errors also raise `InvalidOperationException`.

For each `var type = options.Struct("Half")` declaration, call
`options.DefineFields(type, ...)` before exporting. For an empty struct,
call `options.DefineFields(type)` with no field arguments. A missing
definition raises an exception naming the struct and leaves an existing
file unchanged. You can finish the definition on the same `CompileOptions`
and export again.

The file includes the values of compile defines. It excludes object IDs,
resolvers and callback code. F5 and Ctrl+F5 use a separate process. To run
a script that calls those members there, supply a
[script implementation](HeadlessHost.md) in `neoCore.hostImplementation`.
Unity continues to use the registered C# callbacks.

## Surface and setup

The C++ [host schema](HostBindings.md#native-inheritance-and-casts)
accepts a parent type in `AddObject`. The current C ABI `NcSchemaObject`
and managed `CompileOptions.Object(name)` register root types only. Their
signatures have no parent parameter. The C ABI version, schema JSON version,
saved image container and backend bytecode are separate compatibility checks.

The managed package requires **C ABI 10**, which adds `NcOptionsExportSchema`.
Rebuild the native plugin for each target together with the managed package.
C ABI 9 introduced `NcHttpCompleteWithStatus`.
C ABI 8 introduced `NcRunLimited` for top-level execution. C hosts resume with
`NcResumeBudget`. Rebuild the native plugin and managed package together.
ABI 7 introduced `NcValueRetain` and changed `NcValueClone` to copy the outer
collection.
The image APIs remain `NcCompileImage` and `NcLoadImage`.
Generate bytes from source with the static
`Program.CompileImage` method. To avoid the managed array length limit, use
`Program.CompileImageToStream` and `Program.LoadImageFromStream` with a
64-bit process. The stream methods transfer chunks and still require a
contiguous native image buffer. The whole image must fit in 4,294,967,295
bytes. Keep the generated bytes if they will be needed again.

After registering a host method, use
`options.MethodDefaults(owner, "Play", "1.0", "false")` to set constant defaults
for its trailing input parameters. Values are NeoCore expressions (a string default
needs source quotes). They are checked at registration and inserted by the compiler;
the managed callback always receives the full signature. See
[default arguments](HostBindings.md#default-arguments). Rebuild the native plugin
when using this new registration API.

The package exposes Program, Instance, Result, Scalar, CompileOptions, typed host
schemas and owning value handles. C consumers use
[NeoCoreC.h](../Unity/NeoCore/NeoCoreC.h), whose `Nc*` entry points use opaque
handles and length-delimited UTF-8 strings. Check `NcGetAbiVersion` rather than
assuming the old NeoScript ABI or result layout is unchanged.

The supported boundary includes int64, binary64, bool, strings, null references,
Vector2/3/4, quaternions, registered object IDs, typed collections, structs and
function values. Unity vectors marshal through float32 components. Quaternion
host values use w,x,y,z; the Unity conversion helpers reorder to/from Unity's
constructor layout.

`CompileOptions.Array` supports `int`, `float`, `bool`, enums, `Vector2`,
`Vector3`, `Vector4` and `Quaternion`. `CompileOptions.Array32` accepts only
`int` and `float`. Use `options.List(ScriptTypes.String)` for a list of strings.
`CompileOptions.Map` and `CompileOptions.Set` require `int`, an enum or
`string` for the map key or set element.

An unsupported type raises `InvalidOperationException` when the collection
type is created, even if no script uses it. In the C API, `NcTypeCollection`
returns zero and `NcOptionsError` supplies the compiler diagnostic.

Register native object types, properties, methods and globals before compilation.
If you call `CompileOptions.Object`, also call `SetResolver` before compiling a
script, creating an image or loading one. This applies even to a type with
no members or globals. C hosts pair `NcSchemaObject` with `NcOptionsSetResolver`.
Omitting the resolver fails program creation with
`host bindings require an object resolver`. Exporting the schema alone does
not require a resolver.

`CompileOptions` also supplies module loading and an optional HTTP transport.
The VM checks [request headers](API.md#http-and-asynchronous-requests) at
`add_header`. The supplied `HttpClientTransport` repeats these checks before
adding either request headers or content headers to the managed message.
Object resolvers validate live IDs at use; do not retain an engine pointer across
script reentry. [HostBindings.md](HostBindings.md) defines the same contract for
C++ and managed adapters.

Use `HostCall.Call` to run a script from a host callback. If a nested
call on the calling instance is refused or fails, the outer call reports
the first error even if the adapter returns a value. This also applies to
direct calls through `Instance.Call` or `NcCall`, including a call to a
[missing export or with wrong arguments](Embedding.md#suspension-and-lifetime).
Look up optional handlers once after loading the program with
`Program.FindFunction` or `NcFindFunction`. For a missing name, the managed
method throws `InvalidOperationException` and the C function returns a failed
result. Neither ends a running script. Do not use `CallLimited` or
`NcCallLimited` on the calling instance, because a nested call cannot have
limits.

`CompileOptions.Event(owner, eventName, callbackType, adapter,
registrationMethod = "AddEvent")` declares typed event registration. Build the
callback type with `options.Function(resultType, parameterTypes...)`. For example,
`options.Event(entity, "OnUpdate", options.Function(ScriptTypes.Void,
ScriptTypes.Float), adapter)` accepts
`GameObject.AddEvent("OnUpdate", OnUpdate)` with `void OnUpdate(float dt)`;
`OnUpdate` need not be exported. Other events on the same member can have different
callback signatures. The name must be a string literal; unknown names and wrong
callback types fail compilation. C hosts use `NcSchemaEvent` with an explicit
registration-method name and length. Schema registration returns a binding ID,
or zero on failure; callback userdata ownership transfers only on success.

`CompileOptions.Method(owner, name, result, parameters, modes, adapter)` declares
`out` parameters with one `ParameterMode` per parameter. The adapter writes them
with `call.OutInt(index, value)`, `OutFloat`, `OutBool`, `OutString`, `OutObject`,
`OutNull` or `call.Out(index, scalar)`. The script passes `out variable`.
The call copies the variable's current value into the argument slot and assigns
the slot back on success, even if the method returns `false` to the script.
Set each output explicitly. An unwritten slot is copied back with its pre-call
value and can overwrite a change that a script callback made to the same variable.
To preserve the callback's change when the method has no result, pass a local
variable and assign it to the original only when the result is valid.
See the [script example](HostBindings.md#out-parameters).

C hosts use `NcSchemaMethodOut` (a `uint8_t` mode per parameter, or `NULL` for
inputs only) and `NcHostOut*`. Version 5 of the C ABI removes
the fixed work allowance and adds an optional time hint for collection.
The managed package checks `NcGetAbiVersion` and must be paired with a plugin
built from the same revision.

The [basic demo](../Unity/com.neocore.unity/Samples~/Basic/NeoCoreDemo.cs)
calls `CollectGarbage()` once per frame. On shutdown
it calls `CollectGarbage(true)` after releasing the instance. The method
returns `void` and throws `InvalidOperationException` on a native failure.
Once the instance is released, the demo detaches the program handle and
disposes it in `finally` even if collection throws. The error still reaches
the caller. A later `OnDestroy` can safely follow `OnDisable`.
`Program.HasPendingCollection` includes suspended work. Continue calling the
collector on idle frames so the pool can return pages after the hold period.
The VM adjusts release work using arrivals per release opportunity. Frames
blocked by graph traversal still contribute arrivals to the estimate.
If the host has a reliable estimate of the time left for collection, it can
call `program.CollectGarbageForFrame(availableMicros)` instead. This hint
allows extra releases when the base work finishes early. It does not enforce a
hard deadline. If outstanding allocations keep rising and the same GC queue
keeps growing beyond its ordinary allowance, the native VM can perform one
[unlimited emergency collection](GarbageCollection.md#emergency-collection)
between frame calls when control returns from script execution. This can
lengthen that frame. The sample also opts into deferred destruction. The default
keeps the previous synchronous release of ordinary collections. Deferred mode
can keep referenced native resources alive longer. Set it only when the host
continues to call the collector between script updates. For an existing build,
rebuild the native plugin and update the managed package together.

```csharp
// 시작할 때 한 번 설정한다.
program.SetDeferredDestruction(true);
program.SetTrimPagesPerCall(4);

// 모든 인스턴스를 갱신한 뒤 프레임당 한 번 호출한다.
program.CollectGarbage();

// 인스턴스와 보관한 값을 놓은 뒤 남은 작업을 정리한다.
program.CollectGarbage(true);
```

A work unit represents an operation such as reading a list slot or hash
bucket. Larger values reduce the number of calls and can increase the
longest call. See [VM collection](GarbageCollection.md) for restart conditions,
work that remains synchronous and the measured tradeoffs.

Inside the adapter, `call.Argument(1)` returns the owning function value,
`call.CallerInstanceId` identifies the script caller and `call.ReceiverId`
identifies the event receiver. They are separate identities. `Instance.Id`
(`NcInstanceId` in C) lets the host maintain its own live-instance lookup;
`NcHostCallerInstanceId` exposes the callback caller in C. Do not treat either
instance ID as an engine object ID or retain a borrowed `HostCall`. Invoke the
stored function through the original live instance's `Call` overload. Queue or
skip events while it is suspended, then resume the existing invocation. Remove
registrations and dispose retained functions before reset, script replacement or
instance disposal. Reset preserves the instance ID and does not remove host-owned
registrations. Never invoke a newly registered callback before top-level execution
finishes. The C ABI and managed package expose registration and identity helpers,
not an automatic event dispatcher or shared-runtime lookup wrapper.

The Basic sample and managed smoke driver illustrate initialization, exported
calls and transform updates. Build the native plugin before importing/playing:

```powershell
pwsh Unity/NeoCore/build_windows.ps1
pwsh Unity/NeoCore/check_managed.ps1
```

The package has Android and iOS build routes under `Unity`; follow the bridge
instructions for toolchain prerequisites. Native plugin artifacts are build
outputs, not source-controlled binaries.

## Ownership and execution

Programs share code across instances. Each instance keeps its own globals,
object IDs and pending execution. Calls expose completion, suspension and failure;
`RequireCompleted()` rejects both errors and unfinished results. Call/Resume budgets,
cancellation/reset, exported globals, image generation and loading, collection operations,
typed JSON and retained function calls are exposed through the typed bridge.

On arrays, `Scalar.Resize` and `NcValueResize` preserve existing elements and
use the array's saved constructor fill for new elements. For example, an
`array<float>(3, 7.5)` resized to four elements gets 7.5 at index 3, even if
the host overwrote the original elements with a bulk copy.

Scripts can use `system.jsonEncode(value, sortKeys?)` and
`system.jsonDecode<T>(text)` after `import system;`. Decoding names the static
target type and checks the input shape, including nested fields and collections;
there is no untyped JSON map fallback. Host-side `Program.ParseJson` and
`Program.ToJson` remain available.

For a typed resource loader, declare the method's return type in `CompileOptions`
and call `HostCall.ReturnJson(text, strictIntegers = true)` from its adapter. C
hosts use `NcHostReturnJson(call, bytes, length, strictIntegers)`. The helper
decodes into that declared result type in the calling program. It returns false
and records a script error when parsing or shape validation fails, so the caller
does not continue with a partial result. The declared result type controls numeric conversion.
A `float` result accepts integer tokens outside int64 when they round to a
finite binary64 value, even in strict mode. Strict decoding reports an int64
range error for an oversized `int` or enum. Passing `false` allows a float64
fallback during parsing, and the declared type still rejects a floating-point
value for an integer field. Script calls use strict integer parsing.
See [JSON conversion rules](JSON.md).

Dispose owned programs, instances, retained values and options explicitly.
Assigning a managed `Scalar` shares its handle. Dispose that handle once.
Use `Retain()` (`NcValueRetain`) to obtain a separately disposable handle to
the **same collection**. Replace calls that used `Clone()` for this purpose
in ABI 6. Use `Clone()` (`NcValueClone`) for an **independent outer collection**.
Both operations copy structs by value and keep nested collections shared.
Dispose each returned handle separately. C callers use `NcValueDestroy`.
Do not dispose or reset an executing instance inside its callback.

### Callback errors

If a managed callback throws, the bridge reports its exception message.
If `Exception.Message` returns `null` or its getter throws, the bridge uses
a message specific to that callback.

| Callback | Where to read the failure | Fallback message |
| --- | --- | --- |
| `SetModuleLoader` during compilation | `Program.Compile` throws `InvalidOperationException` with the import location | `Module loader failed` |
| `SetHttpTransport` | The script callback receives `false` and the error text | `HTTP transport failed` |
| Method, property getter or setter, event registration | The script call returns `ExecutionStatus.Failed` with the message in `Result.Error` | `Host callback failed` |

For example, a transfer can finish with `request.wait() == true` even when
the transport threw. Check the success flag in the [completion callback](API.md#waiting-for-one-request)
before using its text as a response body. Later requests can use the same transport.

Dispose `CompileOptions` even if compilation fails. On success, the program
and its instances can keep callbacks alive after the options are disposed.
The bridge releases each callback when its last native owner is gone.

### Managed cleanup

Use and dispose owned values on the thread that created them. The finalizer
queues abandoned handles. `Resources.Drain()` releases queued handles for the
calling thread and runs before normal instance and value operations. Inside
`Task.Run`, use `using` within the same synchronous work item. Completing a task
can leave its pool thread alive.

Stop all script and host work before calling `Resources.DisposeAll()`. It tries
each registered resource once in reverse registration order, including queued
values. Only this teardown pass can release a value after its owning thread
has exited. A value owned by another live thread remains registered. Dispose
it on its owner, or retry cleanup after that thread has exited.

Cleanup reports errors after the pass. A single failure keeps its original
exception. Several failures produce an `AggregateException`. Both the editor
reload guard and the runtime subsystem reset detach the process-wide log
sink even when cleanup reports an error.

Callbacks must obey their declared signature. Their argument/return accessors
are not dynamic coercion APIs. Retained closures cannot migrate to another
instance or survive reset as executable callbacks. Named functions may be used
by peer instances of the same compiled program.

The HTTP adapter runs one transfer at a time per runtime off the script thread.
`HttpRequest.TimeoutMs` and `NcHttpTimeout` give the milliseconds remaining
after queueing, rounded up, or `-1` for an unlimited transfer. Requests that
expire while queued skip the adapter and [report failure to the script](API.md#http-and-asynchronous-requests).
A transport observes cancellation and returns an owned response. It must not
call Unity main-thread APIs or reenter the VM from its worker callback.
Install a transport explicitly. A pending script `wait()` returns
`ExecutionStatus.Suspended` even on an unlimited call. On subsequent frames
call `instance.Resume()` (C hosts use `NcResume`) while the result is suspended.
Check for completion before reading the value or calling `RequireCompleted()`.
For a script that must continue updating during the transfer, call
[`system.async_poll()`](API.md#processing-responses-each-frame) in its update
function instead of waiting. Script callbacks run on the thread driving the
instance and can themselves suspend.

`HttpClientTransport` copies the server's code to `HttpResponse.StatusCode`.
A custom transport can return `new HttpResponse(true, body, statusCode: 404)`
for a completed transfer with a missing resource. C hosts use
`NcHttpCompleteWithStatus` to supply a code. Omitting the managed constructor
argument or calling `NcHttpComplete` reports zero. The script reads the
result with [`request.status_code()`](API.md#http-and-asynchronous-requests).

## Validation limits

C ABI smoke and managed P/Invoke tests run without a Unity Editor license.
`Unity/NeoCore/check_managed.ps1` also runs the [importer regression](../Unity/NeoCore/SourceImporterSmoke.cs)
with a test import context that records errors and asset registration.
`Unity/NeoCore/check_unity.ps1` exercises the importer, PlayMode sample and domain
reload in an installed, licensed Editor. A successful native/managed check alone
does not certify PlayMode or every mobile device. See the bridge README for
available platform scripts and observed validation.

### Basic demo teardown check

The native bridge passed the C, boundary and integration tests in Debug and
Release. The managed smoke test used platform stubs. A simulated native
failure from the collector propagated an exception, with both fields cleared
and the program disposed. Repeating shutdown succeeded. The PlayMode smoke
now cycles the enabled state as well. An Editor run remains unverified.

For the success path, the two optimized managed demo versions shared the same
Windows x64 Release plugin (IPO off), actual demo script and Unity API stubs.
Timing 32 disables per trial, excluding setup, took 259.7 µs (254.2–263.6)
before and 261.7 µs (252.8–274.2) after. Each handle was checked before and
after disposal. One warmup round preceded five alternating rounds in one
process, each using the best of five trials after warmup. The ranges overlap.
The measured interval runs cleanup without script dispatch.
