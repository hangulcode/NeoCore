# NeoCore in Unity

Use the typed [Unity package](../Unity/com.neocore.unity) and
[bridge build instructions](../Unity/NeoCore/README.md). Scripts use `.nc`.
The importer, runtime wrappers and native plugin compile through the static
NeoCore frontend; the former NeoScript plugin is a separate product.

## Surface and setup

The C++ [host schema](HostBindings.md#native-inheritance-and-script-targets)
accepts a parent type in `AddObject`. The current C ABI `NcSchemaObject`
and managed `CompileOptions.Object(name)` register root types only. Their
signatures have no parent parameter. The C ABI version, schema JSON version,
saved image container and backend bytecode are separate compatibility checks.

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

Register native object types, properties, methods and globals before compilation.
`CompileOptions` also supplies module loading and an optional HTTP transport.
Object resolvers validate live IDs at use; do not retain an engine pointer across
script reentry. [HostBindings.md](HostBindings.md) defines the same contract for
C++ and managed adapters.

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
`OutNull` or `call.Out(index, scalar)`; scripts call the member with
`out variable`. An unwritten `out` parameter leaves the script variable unchanged.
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
The VM adjusts release work using recent arrivals and changes in queued work.
If the host has a reliable estimate of the time left for collection, it can
call `program.CollectGarbageForFrame(availableMicros)` instead. This hint
allows extra releases when the base work finishes early. It does not enforce a
hard deadline. The sample also opts into deferred destruction. The default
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
registrations. Never invoke a newly registered callback before initialization
returns. The C ABI and managed package expose registration and identity helpers,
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
cancellation/reset, exported globals, image save/load, collection operations,
typed JSON and retained function calls are exposed through the typed bridge.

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
A copied managed Scalar containing an owned handle shares that handle; use
`Clone()` when an independent handle is required. Dispose does not deep-destroy
other shared collection aliases. Runtime resources are not freed from arbitrary
GC finalizer threads. The editor reload guard releases tracked resources before
a domain reload. Do not dispose/reset an executing instance inside its callback;
the API checks active execution.

Callbacks must obey their declared signature. Their argument/return accessors
are not dynamic coercion APIs. Retained closures cannot migrate to another
instance or survive reset as executable callbacks. Named functions may be used
by peer instances of the same compiled program.

The HTTP adapter runs transport work off the script thread. A transport observes
cancellation and returns an owned response; it must not call Unity main-thread
APIs or reenter the VM from its worker callback. Script completion callbacks run
when the instance processes completion. Install a transport explicitly; the core
does not contain an HTTP implementation.

## Validation limits

C ABI smoke and managed P/Invoke tests run without a Unity Editor license.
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
