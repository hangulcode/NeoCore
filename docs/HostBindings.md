# Typed C++ host bindings

NeoCore resolves registered host members and their signatures before script
execution. Include [`NeoCoreHost.h`](../NeoSource/NeoCoreHost.h), link
the `NeoCore::Runtime` CMake target. Create a public `Runtime` with the bindings
when several programs must share one backend VM. The static `Program::Compile`
overload remains a convenience for an isolated program/runtime.
VM frame and global slots carry payloads. The host boundary checks values
against the signatures resolved by the frontend.

## Schema and execution connections

`HostSchema` contains nominal object types, global names, method signatures, and
property types with separate read/write permissions. `HostBindings` adds callable
C++ adapters, an object resolver, resolver user data, and initial global IDs.
The schema contains no live object pointers or executable function addresses.

If the schema declares any native object type, pass a resolver to
`HostBindings` even if you only store or forward IDs. NeoCore registers
`is` and `as` for each object type, including types without members or globals.
`HostBindings::Validate` and `Runtime::Create` report
`host bindings require an object resolver` if it is missing. The same check
runs before the standalone `Program::Compile`, `CompileImage` and `LoadImage`
helpers create a program. Schemas containing only value types such as structs
and enums need no resolver. You can also prepare or export a schema for
tooling without creating any runtime bindings.

During registration the schema indexes each object's declared methods, events
and properties by name. Global names have a separate index. `Prepare` reuses
these tables for root types and merges inherited entries for derived types.
Extending a schema copy leaves the original's lookup tables intact. Binding IDs
follow registration order regardless of the order of the hash tables.

Runtime linking checks duplicate native names in a temporary hash set and
releases it when registration closes. Compiled calls still use binding IDs.
The schema file format is unchanged. Rebuild C++ hosts together with the
library when updating the `HostSchema` headers.

Supported parameter/property types are `int` (int64), `float` (binary64), `bool`,
`string`, `Vector2`, `Vector3`, `Vector4`, `Quaternion`, registered native object
types, typed lists/maps/sets/arrays, structs and function values. Strings, collections,
function values and object types may carry null; value types never do. Methods also
support `void` results. Ordinary methods have one exact signature;
event registration selects a declared callback signature by a literal event name.
Scripts receive ordinary int-to-float widening before the call. Host methods may also declare the `out` parameters described below.

`TypeRegistry` checks collection types when the host registers them.

| Registration | Supported types |
| --- | --- |
| `ArrayOf(element, &error)` | `int`, `float`, `bool`, enums, `Vector2`, `Vector3`, `Vector4` and `Quaternion` |
| `Array32Of(element, &error)` | `int` and `float` |
| `MapOf(key, value, &error)` | `int`, enum or `string` keys and any storable value type |
| `SetOf(element, &error)` | `int`, enums and `string` |

A rejected registration returns `InvalidType` without allocating a type ID.
The optional error string receives the compiler diagnostic and is cleared
on success. JSON schema import and image loading also reject unsupported
keys and elements, even in unused signatures. The console reports a rejected
schema against the JSON file, without a script line number.

Host bindings and built-in APIs share one signature model: the compiler checks a
host method call with the same routine it uses for built-in APIs. `HostBinding`
carries `parameterNames` and `parameterModes` for that model.

## Native inheritance and casts

Register one optional parent per native class. Register the parent first and
declare each member on its owner only. The [mini game](../Samples/neocore/minigame/README.md#native-class-hierarchy)
uses the following hierarchy.

```cpp
NeoCore::HostSchema schema;
const auto entity = schema.AddObject("Entity");
const auto object = schema.AddObject("GameObject", entity);
const auto mover = schema.AddObject("Mover", object);
schema.AddProperty(entity, "Id", schema.Types().Int(), true, false);
schema.AddMethod(mover, "MoveX", schema.Types().Void(), {schema.Types().Float()});
schema.AddGlobal("this", object);
std::string diagnostic;
if (!schema.Prepare(diagnostic)) throw std::runtime_error(diagnostic);
```

After declaring the types, you can register their members in either order.
If a parent already declares a conflicting member, the child registration
fails immediately. If you register `Mover.Stop` first and add `Entity.Stop`
later, both registrations succeed. `Validate(error)` and `Prepare(error)`
then report `inherited method conflict: Mover.Stop`. Declare the shared
method once on `Entity` so that `Mover` inherits it.

A parent and child can share an event registration method such as `On`
when their event names differ. For example, `FindEvent(mover, "On", "Jump")`
and `FindEvent(mover, "On", "Stop")` can resolve a child event and a parent
event respectively. Reserve `On` for events throughout that hierarchy.

Prepare the completed schema before creating the bindings. Runtime linking
also prepares an unprepared schema. Inherited properties, methods and events
reuse the declaring owner's binding IDs. The resolver receives the requested
type, which can be an ancestor of the live object. Check the handle first,
then `schema.Types().IsNativeSubtype(actual, requested)`. Return a pointer
adjusted to the requested C++ base before converting it to `void*`. Returning
a derived pointer as `void*` first can lose a base-pointer adjustment.

```nc
void Advance(float dt)
{
    Mover mover = this as Mover;
    if (mover != null) mover.MoveX(dt);
}

int MoverId(GameObject candidate)
{
    Mover mover = candidate as Mover;
    return mover == null ? 0 : mover.Id;
}
```

The compiler uses the schema type of `this` just as it does for any other
host global. Here `this.Id` is valid and `this.MoveX(dt)` fails to compile.
Upcasts preserve the ID. For related native types, `is` and `as` test the
current object through the resolver. Null, stale and
incompatible handles produce `false` and `null` respectively. A successful cast
does not extend object lifetime. Mutable collections and callback signatures
keep their declared types.

### Passing native handles from C++

`Scalar::Object(typeName, id)` carries the native type and a nonzero ID.
Use the registered type of the handle, including when the destination
declares one of its ancestors. For example, with the hierarchy above,
a script can export the following function and global.

```nc
export int ReadId(Entity value) { return value.Id; }
export list<GameObject> objects = [];
```

After the instance has run its top-level code, a C++ host can pass the
same live `Mover` to both destinations.

```cpp
const auto mover = NeoCore::Scalar::Object("Mover", id);
const auto result = instance->Call("ReadId", {mover});
instance->ReadGlobal("objects").value.Append(mover);
```

The receiving program checks the supplied name against its registered
native hierarchy. This also applies to handles returned by script calls,
writes to exported globals, map values and struct fields. An upcast keeps
the ID. Reading the list element back gives a handle labeled `GameObject`,
the element's declared type. Use a checked `as` cast in script to narrow it.

Unknown types, sibling types and implicit downcasts are rejected. A
`list<Mover>` cannot replace a `list<GameObject>`. The check on an individual
handle does not change the types of collections or callbacks. The resolver
still validates the live object when script code accesses its members.

## `out` parameters

The schema rejects [reserved identifiers](StaticTyping.md#declarations-and-functions)
such as `is`, `as` and `out` for types, fields, members, parameter names and
globals. An output parameter can use the name `value` and the mode `Out`.

Register a method with parameter names and modes to declare outputs:

```cpp
using NeoCore::ApiParameterMode;
const NeoCore::HostBindingId id = schema.AddMethod(store, "TryGet", types.Bool(),
    {types.String(), types.Int()}, {"key", "value"},
    {ApiParameterMode::In, ApiParameterMode::Out});
bindings.Bind(id, [](NeoCore::HostCall& call) {
    std::int64_t found;
    const bool ok = Lookup(call.String(0), found);
    call.OutInt(1, ok ? found : call.Int(1));
    call.ReturnBool(ok);
    return true;
});
```

The names and modes lists are either empty or as long as the parameter list.
An `out` parameter must be among the first 31 parameters. Its script argument
must be a plain writable variable of exactly the parameter type. To pass a
`for` counter as an `out` argument, copy it to a writable local first.

The call copies the variable's current value into the argument slot. The host can
read that value with the ordinary accessors, such as `call.Int(1)`. On success,
the slot is assigned back to the variable, even when the method returns `false`
to the script. If the host omits `OutInt()`, the slot still holds the pre-call
value. Copying it back can overwrite a change that a script callback made to the
same variable during the call.

Set each `out` slot to the value the caller should receive on every successful
return. The output setters are `OutInt`, `OutFloat`, `OutBool`, `OutString`,
`OutVector2..4`, `OutQuaternion`, `OutObject`, `OutNull` or `OutValue`.
Structs arrive as copies. An invalid output index, mode or type fails the call.
A failed call skips output assignment.

If a callback can change a global such as `gold`, pass a local variable and
assign to the global only when the method reports a valid result. In this
example a lookup miss preserves any change the callback made to `gold`.

```nc
export int gold = 100;

export void RefreshGold() {
    int newGold = gold;
    if (Host.TryGet("gold", out newGold)) {
        gold = newGold;
    }
}
```

Properties, events and script-implemented console host members cannot have `out`
parameters. The mode is part of the host contract: schema files record
`parameterNames`/`parameterModes` only when present, and an image compiled against
`out` parameters is rejected by a host schema without them.

Create all schema entries before constructing `HostBindings`. Bind every method,
getter, setter, and global before creating the runtime, even if a source file
does not use them. Failed registration/connection operations return failure and set
`LastError()`; `Validate(error)` checks the complete configuration.

For example, the metadata for a mutable counter can be declared as follows:

```cpp
NeoCore::HostSchema schema;
const NeoCore::TypeId counter = schema.AddObject("Counter");
schema.AddProperty(counter, "Count", schema.Types().Int(), true, true);
const NeoCore::HostBindingId add = schema.AddMethod(
    counter, "Add", schema.Types().Void(), { schema.Types().Int() });
schema.AddGlobal("Counter", counter);
const NeoCore::HostProperty* count = schema.FindProperty(counter, "Count");
```

Check each registration result in production code. `count->getter` and
`count->setter` are separate binding IDs; `0` means that accessor is absent.
Connect both accessors, `add`, and the global through `HostBindings`, then call
`Program::Compile(source, bindings, error, sourceName, debug)`.
The type and global may both be named `Counter`. A user declaration cannot hide
a registered type/global, and scripts cannot instantiate a native type.

The corresponding checked source can use:

```cpp
Counter saved = Counter;
saved.Count = 4;
saved.Add(3);
int previous = saved.Count++;
```

`HostBindings::Bind(id, callback)` connects a `bool(HostCall&)` adapter.
Inside an adapter, use the accessor required by its declared signature:
`Int`, `Float`, `Bool`, `String`, `Vector2`, `Vector3`, `Vector4`, `Quaternion`,
or `Object`/`ObjectId`. For string, collection, function and object parameters,
check `IsNull` before accessing the payload: a script may pass null, and the adapter
decides whether that is acceptable. These accessors are not dynamic
conversions; matching them to the registered signature is the adapter's contract.
`Receiver()` supplies the already-resolved object for the member's owner type.

Each invocation owns its argument snapshot until its adapter returns. Short
signatures containing only numeric, boolean, enum or vector values (including
quaternions) use inline storage. Longer signatures and signatures with references
use separate argument storage. A nested call has its own snapshot in either case.
Keep a copy of any value you need after the adapter returns.

Use `HostCall::Argument` and `ReturnValue` for owning aggregate/function values.
Declare struct names and fields in `schema.Types()` before binding members;
indirect cycles such as `list<Node>` are supported, while recursive inline struct
values are rejected. Collections retain fixed types and shared identity; structs
copy by value across the host boundary.

Use the matching `Return*` method for a non-void result, or `ReturnNull` for a
reference-typed result that has no object. Return `true` without a result for a void
method/setter. An omitted/wrong result kind, or a null result for a value type, fails
the host call.
`Fail(message)`, a `false` callback result, and thrown C++ exceptions also become
script runtime errors. Object results are IDs; their liveness is checked when
they are subsequently resolved for use.

## Struct field defaults

`AddStruct` reserves the name for forward references. Complete every declaration
with `DefineStruct` before creating a runtime or compiling source or an image,
even if no script uses it. Use `DefineStruct(type, {})` for an empty struct.
The matching C calls are `NcSchemaStruct` and `NcSchemaStructFields`.

Set `StructField::hasDefault` to supply a value in `HostSchema::DefineStruct`.
Use `TypeRegistry::SetStructFieldDefault` to change it by field index. Both
operations and JSON schema loading apply the same checks.

| Field type | Default storage and constraints |
| --- | --- |
| `int`, enum | `defaultInteger` holds a signed 64-bit value, including unnamed enum values. |
| `bool` | `defaultInteger` must be 0 or 1. |
| `float` | `defaultNumber` must be finite. |
| `string` | `defaultText` must be valid UTF-8 without NUL, at most 32,767 bytes. |
| `Vector2`, `Vector3`, `Vector4`, `Quaternion` | The first 2, 3 or 4 entries of `defaultVector` must be finite. Quaternion order is w, x, y, z. |

Leave `hasDefault` false for other types. To remove a default, pass a field
of the declared type with `hasDefault` false. A rejected definition leaves
the struct available for a corrected definition. A rejected update preserves
the previous default. Check `schema.LastError()` after a failed definition
or pass an error string to the setter. The diagnostic identifies the declared
struct and field, for example `Settings.weight`.

## Typed event registration

A function variable passed to event registration can hold `null`. Check
`callback.kind()` before storing the value. Calling a null value through
`Instance::Call` fails with `callback is null`.

Use `HostSchema::AddEvent(owner, eventName, callbackType, registrationMethod)` to
declare an event whose callback is a function type; a script cannot register a `null` literal. The final argument
defaults to `"AddEvent"`. Each event returns its own binding ID; connect that ID
through `HostBindings::Bind` just like an ordinary method. Registration itself
returns `void` and accepts `(string, callbackType)`. Callback results may have any
supported function return type.

```cpp
const NeoCore::TypeId object = schema.AddObject("GameObjectType");
const NeoCore::TypeId updateType = schema.Types().FunctionOf(
    schema.Types().Void(), { schema.Types().Float() });
const NeoCore::TypeId hitType = schema.Types().FunctionOf(
    schema.Types().Void(), { schema.Types().Int() });
const NeoCore::HostBindingId update = schema.AddEvent(object, "OnUpdate", updateType);
const NeoCore::HostBindingId hit = schema.AddEvent(object, "OnHit", hitType);
schema.AddGlobal("GameObject", object);
```

These signatures accept the original callback-registration style in checked `.nc`:

```cpp
void OnUpdate(float dt) { /* update script state */ }
void OnHit(int damage) { /* handle the event */ }
GameObject.AddEvent("OnUpdate", OnUpdate);
GameObject.AddEvent("OnHit", OnHit);
```

The first argument must be a string literal. Escapes in that literal are decoded
before lookup; event names are case-sensitive and must be nonempty without NUL.
Variables, `const` names and computed strings are not accepted by this specialized
registration path. An unknown event, mismatched callback signature or wrong argument
count fails compilation. Function values and closures of the declared type are
accepted; the callback function does **not** need `export`. `export` is required
for host lookup by function name, not for passing a checked function value.

[Editor completion](EditorAnalysis.md#host-and-module-inputs) offers event
names inside the first argument, including events inherited by the receiver.
Signature help and hover show the selected event's callback type. Without a
recognized literal name, the editor shows `callback` without a type. The
compiler still requires an exact match.

Different events under one registration method may have different callback types.
Duplicate event names, ordinary methods with the same member name, and conflicting
properties are rejected. General method overloading is still unsupported. For
hosts that intentionally accept dynamic event names with one uniform callback type,
register an ordinary `AddMethod` instead and validate the name in the adapter.
`FindEvent(owner, registrationMethod, eventName)` retrieves a specific event binding;
`FindMethod` alone returns only the first member representative. Saved images include
event names and signatures in their schema compatibility check.

An event adapter receives the literal name in `HostCall::String(0)` and an owning
function value in `HostCall::Argument(1)`. Store that function, the caller's
`CallerInstance().Id()`, and the receiver's `ReceiverId()` separately. The receiver
can be another object or a shared service; it does not identify the callback's
script instance. Store the registration during initialization and dispatch it only
after initialization returns. Resolve the original caller through
`Runtime::FindInstance` and invoke `Instance::Call(function, arguments)` when idle.
Keep a suspended invocation for `Resume`; queue or skip subsequent events according
to the host's policy.

NeoCore does not own an event dispatcher. The host controls duplicate-registration
behavior, removal, event order and object lifetime. Remove registrations and dispose
their function values on reset, script replacement or teardown; an instance ID
survives reset and a named callback could otherwise run against the new state.
Discard registrations whose caller or receiver has been destroyed. Retained
function values keep program data alive, but do not keep an instance or engine
object alive. The [mini game](../Samples/neocore/minigame/README.md) demonstrates
registration, per-instance delivery and cleanup.

## Vector values and property components

Register vector property and method signatures with `schema.Types().Vector2()`,
`Vector3()`, `Vector4()`, or `Quaternion()`. Host adapters use the corresponding
`HostCall` accessor and `ReturnVector2`/`ReturnVector3`/`ReturnVector4`/
`ReturnQuaternion`. These return or accept small owning `Vector2Value`,
`Vector3Value`, `Vector4Value`, and `QuaternionValue` structs with float32 fields.
Vectors use `x, y, z, w` order; quaternions use **`w, x, y, z`**.
Returning a quaternion for a Vector4 signature, or a vector of the wrong
dimension, is a host-contract error even when their storage sizes match.

Vector arguments are copied before any object resolver runs and survive script
reentry. No adapter receives a borrowed pointer into a VM vector. A local script
copy of a host vector is independent from the host property.

For a registered `Position: Vector3`, `object.Position.x = 3.0` evaluates the
right-hand side first, captures the receiver ID once, reads Position, changes
its x component, and writes the resulting Vector3 through the setter. `+=` and
pre/post-increments follow the same path. Both the getter and setter separately
resolve the captured object ID; deletion or type mismatch prevents the next
callback. Component writes require both accessors, while assigning an entire
vector can use a write-only property. Host component references are not supported.

The [vector host regression](../Tests/neocore_vector_host_regression.cpp) provides
a complete schema, value adapters, object-ID resolver, and mutation/error cases.

## Struct-valued properties

Suppose `root.stats` is a readable and writable host property returning a
`Stats` struct. Both statements update the host.

```c
root.stats.hp = 60;
root.stats.part.pos.x += 2.0;
```

The compiler evaluates the right-hand side first and captures the receiver
ID once. It calls the getter once, updates the requested field in the returned
copy and passes the entire struct to the setter once. This also applies to
nested structs, vector components, compound assignments and prefix or postfix
updates. A postfix update returns the old field value. A failed read or
arithmetic operation skips the setter. A setter failure reaches the caller
at the original write expression.

A field update requires both accessors. A whole-property assignment such as
`root.stats = replacement;` only needs the setter. Replacing a collection field
also writes the struct back. Mutating a shared collection through
`root.stats.items[0] = 77;` updates that collection directly and skips the
`stats` setter. Similarly, writing a property of an object stored in the
struct invokes that object's setter.

See the [native host tests](../Tests/neocore_host_regression.cpp) and
[script binding tests](../Tests/neocore_headless_cli_regression.py).

## Object IDs and ownership

`ObjectHandle` is an opaque unsigned 64-bit ID. `0` denotes null. Object
globals, arguments and results may carry it. Scripts cannot convert IDs to
integers, manufacture objects, or inspect pointer bits. Compatible native
handles support equality.
Script variables copy IDs; they do not own or retain the corresponding C++ object.

The resolver receives `(userData, declaredType, objectId)` and returns a borrowed
pointer or null. It must validate both the object's current identity/liveness and
the requested nominal type. Use a registry/generation scheme that prevents stale
IDs from silently referring to replacement objects. A stored ID is not proof that
the object is still alive.

Before a member adapter runs, NeoCore rejects a null receiver, then resolves the
receiver and all non-null native object arguments. An invalid one fails the call
before the adapter starts, even if the adapter would not have accessed that argument.
Null arguments remain null without calling the resolver. The resolver must be a side-effect-free
lookup: do not reenter scripts, destroy objects/programs, or invalidate pointers
while another argument is being resolved.

`Runtime` snapshots the schema, function connections, and initial global IDs once.
Its programs share that immutable registration set; changing the original
`HostBindings` afterward does not update the runtime. Static `Program::Compile`
creates the equivalent snapshot in its isolated convenience runtime.
The resolver's user-data pointer and any pointers captured by callbacks are not
deep-copied or owned by NeoCore; keep their target registry/data alive for the
lifetime of every instance that can use them. The host also controls object
destruction and ID reuse.

Host globals cannot be rebound from script, but writable object properties can
change. `Instance::SetHostObject(name, id, error)` changes a global ID in that
instance without recompiling or changing its siblings. Set it before `Run` when
file initializers must observe the instance-specific object. The next access reads
the new ID; a script variable that previously copied the global still holds its
previous ID. `Program::SetHostObject` targets only the program's default instance.
For all host globals, zero reads as null and a member access fails at runtime.
The resolver checks a nonzero ID on member access and during
[native type tests and casts](#native-inheritance-and-casts).

## Shared runtime, programs and execution instances

The host ownership hierarchy is one `Runtime`, several compiled `Program` objects,
and independent `Instance` objects for each program. `Runtime::Compile` and
`Runtime::LoadImage` use the same backend VM, binding snapshot and execution-context
pool. This avoids allocating a separate backend runtime for every script asset.
Static `Program::Compile` and `Program::LoadImage` remain isolated convenience
entry points; use the runtime methods for engine-wide sharing.

`Program::CreateInstance(error)` creates an independent set of globals, bound
global IDs, and invocation state. Creation and `Reset` prepare constant values
and type defaults. `ReadGlobal` and `WriteGlobal` do not execute script code.
`Run` or the first `Call` executes top-level statements and dynamic initializers
in source order. For example, `export list<int> values = [3,5];` reads as
`null` until execution reaches that declaration. A failed top-level run keeps
its error until reset. See [setting globals before the first run](Embedding.md#setting-globals-before-the-first-run).
Instances retain the shared code even if the `Program` factory is destroyed.
Programs and instances retain their shared runtime implementation. They do not
allocate a separate VM per object. The public `Runtime` wrapper is the host's
entry point for looking up live instances and should remain available while the
host has queued events.

`Program::Run`, `Call`, `Resume`, `IsSuspended`, and `SetHostObject` are convenience
operations on one default instance. Explicit instances are suitable for several
objects using the same compiled script. All programs and instances sharing a
runtime must execute serially on one host thread; this interface does not promise
parallel VM access.

The runtime fixes its binding snapshot and HTTP transport at creation. Supply
module loaders, definitions and assembly output options to each compile call;
runtime creation does not establish defaults for those options. Compilation,
image loading and image saving are rejected during execution in that runtime.
Perform them between host execution calls, including while instances are suspended.

Shared allocation does not make program-local types or function indices
interchangeable. Runtime-owned collections, structs and functions still cannot
be passed between different programs, even in the same runtime. A host may copy
plain scalar/vector values or reconstruct data under the destination program's
declared type. Cross-program calls and exported-value exchange need an explicit
typed host contract.

`Instance::Call` and `Resume` return `Result` with `ExecutionStatus::Completed`,
`Suspended`, or `Failed`. `ok()` is true for both successful completion and a
successful suspension; use `suspended()` or `Instance::IsSuspended()` to decide
whether another host frame must resume execution. `sleep(0)` suspends once rather
than running the continuation inside the current call. Positive sleep uses elapsed
real time and takes integer milliseconds. Negative sleep durations clamp to zero;
durations above `INT32_MAX` milliseconds fail at runtime. `Resume(deltaTime)` accepts
a finite, nonnegative duration within the float32 range, but that parameter is currently reserved and does not advance the
sleep timer. A resume may suspend again, complete or fail. An HTTP `wait()`
can suspend even an unlimited call. A host that runs frame updates on the same
instance can use [script polling](API.md#processing-responses-each-frame).

Errors belong to the instance that ran the script. A host callback in A can
call `B.Call`, `B.Run` or `B.Resume` on another instance of the same runtime.
If the host handles B's failure and returns success, A can keep running or
resume later. B's result retains its own error and stack. Use `HostCall::Fail`
to report a failure to A explicitly.

`HostCall::CallScript` reenters A itself. Its first failure propagates to the
outer call even when the host ignores the result and returns success.
If a host calls `A.Call` directly and the call is refused or its script
fails, NeoCore ends A's active execution. This also applies when A
calls B and B calls back into A. NeoCore discards the return value and
`out` values of the host method whose caller was unwound. The outer call
on A reports the first script error. B can still handle that error and
return its own result.

If the host calls more handlers for the same event, a later handler can
finish a `list.sort` or `map.sort` and run the statements that follow. The
sort checks its own comparator calls. A successful sort leaves the first
error and its source location intact for the outer call.

To limit top-level execution, complete [`Run(limits)`](Embedding.md#suspension-and-lifetime)
before dispatching events. The limits passed to `Call` apply only to the
requested function. Creation and reset always finish variable initialization
without suspension. A callback cannot pass limits when it calls the instance
that is executing it. NeoCore refuses such a call and
[ends the outer call](Embedding.md#suspension-and-lifetime) with the same error.

One instance owns one pending execution. Calling a new exported function while it
is suspended fails without replacing the pending call. Queue such events in the
host until the instance is idle. If top-level execution suspends during the first
`Call`, the instance retains the original function and its owned argument values.
`Resume` continues top-level execution and starts the retained call once the
file finishes. Do not submit it again. Later calls do not queue while the instance is busy.
Destroying a suspended instance abandons its own pending execution and leaves
other instances intact.

See the [mini game host](../Samples/neocore/minigame/README.md) for one program
shared by three instances, frame/event dispatch, callback reentry, suspension, and
object destruction between sleep and resume.

## Reentry, borrowing, and execution order

`HostCall::CallerInstance()` identifies the instance executing the callback.
It is independent of `ReceiverId()`: a script can call a method on another object
or on a shared service. `Instance::SetUserData`/`GetUserData` associate a non-owning
host context with that instance; `HostCall::InstanceUserData()` reads the same
context. In contrast, `HostCall::UserData()` is the shared resolver/binding context.
NeoCore neither owns nor frees either user-data pointer.

For delayed events, retain the caller's `Id()` and an owning function value from
`HostCall::Argument`, rather than a `HostCall` or an `Instance*`. On delivery,
look the ID up with `Runtime::FindInstance`, discard an event whose caller no
longer exists, and invoke the value on that resolved instance through `Call`.
The returned instance pointer is borrowed only for the current synchronous host
operation. A live instance can be suspended; queue the event until it becomes
idle. An instance keeps its ID across `Reset`; the host must cancel queued events
that belong to the previous script state. Reset invalidates captured closures,
so a retained callback can still fail even when the host finds an instance.
Treat that failure as an expired callback instead of redirecting it to another
instance. Neither the caller ID nor its user-data pointer pins an engine object;
continue resolving engine object IDs separately on each access.

`HostCall` copies scalar/string/vector arguments and object IDs before resolver callbacks
run. These snapshots survive synchronous script reentry. Object pointers returned
by `Receiver`/`Object` are borrowed only until reentry or an external lifetime
change; they are not pinned resources.

Use `HostCall::CallScript(name, arguments)` for a synchronous nested call. It uses
the checked `Instance::Call` boundary of the invoking instance. Typed native,
null and aggregate arguments follow their registered signatures. A shared service callback
therefore reenters its caller's instance. Reentry while that instance's top-level
code is running is rejected. It invalidates the host call's cached object
pointers before and after execution. Reacquire them through `Receiver`/`Object`
after a successful nested call. If the outer script is running under a
host timeout or instruction budget, `CallScript` fails even when the nested
function would finish immediately. A debugger slice budget alone permits
reentry. A nested failure is sticky: ignoring its `Result`
and returning `true` cannot turn the outer host call into success.

A direct `CallerInstance().Call(...)` follows the same rule, even when it
fails before the script starts, for example because an export is missing or the
argument count is wrong. The outer call
[ends at the host call](Embedding.md#suspension-and-lifetime). Use
`Program::FindFunction` to check for an optional handler. Prefer `CallScript`
for reentry. Direct calls leave cached object pointers in place, so use
`ResolveReceiver` or `ResolveObject` before accessing an object again.

Ordinary script calls during top-level execution are checked separately.
The compiler rejects a call that can reach a read or write of a file variable
before its initializer completes, including through recursive/transitive calls.
Variable preparation at creation and reset makes no host calls. Bind host
objects before `Run` or the first `Call`. Dynamic initializers can use them,
but their callbacks cannot reenter script code until top-level execution
finishes. A failed top-level run is remembered until reset.

If another host callback or deletion path changes object lifetime without going
through `CallScript`, use `ResolveReceiver`/`ResolveObject` to force a new lookup.
Check returned pointers before dereferencing them. Never continue using an old
local C++ pointer merely because the wrapper's cache was invalidated. Do not
destroy the executing `Instance` (or a `Program` owning its executing default
instance), and do not invoke instances sharing the runtime concurrently from
another thread. Retaining a `HostCall`, borrowed pointer, or argument reference for later
asynchronous execution is unsupported. Retain an owning function value instead
and invoke it through the checked instance/host-call API. Closures remain bound to
their creating instance and are rejected after reset or in a peer instance;
named function values can execute in peers sharing the same program.

A property read invokes its getter. Assignment first evaluates the right-hand
side, then the entire target receiver path once. Compound assignment then reads
the property, computes the result, and calls its setter. Pre/post-increments keep
their usual result values. Nested property paths preserve these rules.
Read-only/write-only misuse is rejected during compilation.

### Synchronous reentry depth

One thread can have an initial script execution and up to 64 synchronous
reentries active at once. The next entry fails with `call stack overflow`
before it runs any script instructions. All instances and runtimes on that
thread share the limit. A different thread has its own count.

For example, A calls a host method that calls `B.Call("OnHit")`. If B calls
a host method that starts C with `C.Run()`, the thread has two reentries.
Resuming a suspended instance through `Resume()` also counts while it is
executing. A return, suspension or failure releases that entry. The normal
rules for [handling a peer's error](#shared-runtime-programs-and-execution-instances)
still apply. Ordinary script recursion such as `Fib(n-1)` stays in the
same interpreter loop and uses the [VM value stack](TypedStorage.md#execution-stack-growth).

With debug information, a rejected reentry into the same instance
reports the script line that called the host method.
For a rejected sort comparator, it reports the line that called `sort`.
The error message, `Error::line` and the innermost stack frame all identify
that call site. The rejected function has not started.

Windows fibers on the same thread share this count even though each fiber
has its own stack. If a host callback switches fibers before returning, its
script execution still counts toward the limit. With 65 such calls pending,
the next entry on that thread fails. Dedicated Windows fiber support,
including per-fiber depth tracking, is not currently under consideration.

Size the host thread stack for the deepest chain the application allows.
A small C++ callback calling the next instance by name used about 5.4 KiB
per level in Windows x64 MSVC Release and 13.4 KiB in Debug, measured
between callbacks. At 64 reentries the Debug example used about 857 KiB
before accounting for the original caller and error handling. Host code,
managed bindings, compiler options and instrumentation affect these costs.
The depth check cannot measure the remaining stack. For long chains such
as damage spreading between objects, queue the next event and dispatch it
after the current call returns.

## Current implementation limits

The frontend fixes member IDs at compilation, and linking chooses typed argument
readers plus fixed callback connections. Execution does not search the object's
member table by name. The loader selects the access operation and fixed slot layout.
Native values still cross a checked boundary. With debug metadata enabled, generated property-helper source
locations map back to the original property operation. With or without debug
metadata, the runtime error snapshot omits generated property and Headless binding
wrappers. It retains the script functions that called them, including callers
across synchronous host reentry. Null-receiver checks, result validation, and lifetime
resolution remain intentional runtime checks. This milestone adds no benchmark
claim.

The diagnostics regression now verifies that a failing registered `Target()` in
`Counter.Target().Count =` followed by `2;` on the next line reports the receiver
line. The compound assignment form is covered too; both already pass through the
current typed expression path without changing evaluation order. Runtime columns
are still unavailable. See [runtime diagnostics](RuntimeDiagnostics.md) for the
structured snapshot and opt-in host-call profiling.

The [host regression](../Tests/neocore_host_regression.cpp) exercises complete
connections, property effects, ID resolution, and synchronous reentry;
the [frontend regression](../Tests/neocore_host_frontend.cpp) covers accepted and
rejected binding syntax.

Native locals, parameters, properties and results can be null. The compiler does not
require a guard; a null check is an ordinary `if`, and an unguarded member access on
a null value fails at runtime. A nonzero ID is not proof that the object is alive;
each host callback still resolves it.

```cpp
void UpdateParent()
{
    GameObject pr = GameObject.Parent;
    if (pr != null) {
        pr.Position.x = 3.0;
    }
}
```

Here the host must register the `GameObject` type/global, the `Parent` object
property, and a read/write `Position: Vector3` property. `pr` keeps the returned parent ID even
if the parent relationship later changes. The saved parent object is resolved
from that saved ID rather than by reevaluating `GameObject.Parent`.

Typed structs, collections and retained function values use owning boundary
values. [Unity.md](Unity.md) describes the corresponding C ABI and managed
adapters. Overloads and general asynchronous script reentry
remain unsupported. Basic sleep and host-driven resume use the instance API.

For an embedded editor, include `NeoCoreDebugger.h` and obtain the runtime-owned
debugger through `Runtime::GetDebugger()`. It attaches to typed `Instance` objects,
uses original `.nc` source locations, and exposes typed stack/variable snapshots.
See [Embedding.md](Embedding.md#embedded-debugging) for execution and lifetime rules;
hosts do not need backend worker handles or the private `DebugAccess` interface.

Type and binding IDs are local to their schema snapshot. Serialized program
images include the schema and validate the supplied host registrations at load;
the current format requires matching registration order. Callbacks, resolvers,
object IDs and transports are reattached rather than serialized. Do not persist
live pointers or treat IDs as stable across independently constructed schemas.

## Predefined enum inputs

Use the same enum type ID for methods, defaults, properties, struct fields,
and function signatures. Register it once during schema setup. Include
`NeoCoreHostSchemaIO.h` and pass the prepared table to each compilation.

```cpp
NeoCore::HostSchemaDocument doc;
doc.enums.push_back({"Mode", {{"Off", 0}, {"On", 1}}});
std::string error;
NeoCore::CompileOptions options;
options.symbols = NeoCore::PrepareSymbols(doc.defines, doc.enums, error);
if (!options.symbols) throw std::runtime_error(error);

auto& schema = doc.schema;
auto& types = schema.Types();
const auto mode = NeoCore::ImportHostEnum(schema, options.symbols, "Mode");
const auto device = schema.AddObject("Device");
const auto changed = types.FunctionOf(types.Void(), {mode});
const auto packet = schema.AddStruct("Packet");
const auto set = schema.AddMethod(device, "Set", mode, {mode});
if (!mode || !schema.AddGlobal("Input", device) ||
    !schema.SetMethodDefaults(set, {"Mode.Off"}) ||
    !schema.AddProperty(device, "Current", mode) ||
    !schema.DefineStruct(packet, {{"Value", mode}}) ||
    !schema.AddMethod(device, "Watch", types.Void(), {changed}) ||
    !NeoCore::ValidateHostSymbols(schema, options.symbols, error))
    throw std::runtime_error(error.empty() ? schema.LastError() : error);
```

`Input.Set()` and `Input.Set(Mode.On)` compile. Passing `1`, an integer constant,
or another enum fails at compile time. A callback for `Watch` must accept
`Mode`. The native adapter uses `call.Int(index)` and `call.ReturnInt(code)`.
An explicit `Mode(n)` preserves unnamed values. Validate the range when the
device accepts only specific codes. A change to enum values affects the
host image contract.

`ImportHostEnum` returns the existing ID for a matching definition. The
type descriptor shares the prepared members and index. Only import types
needed in signatures. Other predefined names are resolved on first source use.
Version 3's `SetMethodEnumParameter` remains available for legacy, required
integer inputs. Use typed enum references from schema version 4 or 5 for new bindings. Each enum name
must use one representation throughout a schema. If you use both APIs for
the same name, the second registration fails and the first remains intact.
Different names may use different representations. A script cannot declare
an enum with the same name as a predefined enum.

## Host migration responsibilities

Export registered types, members, globals and compile defines with
`HostSchemaDocument` from `NeoCoreHostSchemaIO.h`. The console accepts the exported
schema for checking, language diagnostics and optional `.nc` mock implementations.
See [HeadlessHost.md](HeadlessHost.md) for the format, CLI workflow, receiver and
object-lifetime rules, and the bounded `Error::diagnostics` list.

- Create one runtime from a complete, fixed schema and binding set. Compile each
  script asset through that runtime and cache its program.
- Create instances for individual script attachments. Set their host context and
  global object IDs before running file initialization.
- Keep engine object registries, ID generation checks and capability checks such
  as UI membership in the host resolver/adapters. Static signatures do not prove
  that an object still exists or has the required current state.
- Replace dynamically shaped arguments/results with exact typed contracts, such
  as separate methods or declared result structs. Register constant optional
  arguments with `SetMethodDefaults`; overloads and arbitrary cross-program
  aggregate transfers need explicit adaptation.

- Drive frame calls and resume pending execution from the host. Queue delayed
  callbacks by caller instance ID and owning function value; resolve the ID at
  delivery and cancel old queued events on reset or script replacement.
- Connect editor breakpoints, stack inspection and stepping through the public
  debugger. The editor still drives execution through the instance API.

## Default arguments

Register the full method signature, then set the defaults for its last N input
parameters before constructing `HostBindings` or a shared runtime:

```cpp
const auto play = schema.AddMethod(audio, "Play", types.Void(),
    {types.String(), types.Float(), types.Bool()});
if (!schema.SetMethodDefaults(play, {"1.0", "false"}))
    ReportError(schema.LastError());
```

These strings are NeoCore constant expressions, not runtime scripts. Registration
parses, type-checks and evaluates them using the compiler. String values include
source quotes (`"\"player\""`); vectors use expressions such as `"Vector3(0,0,0)"`.
Null is valid only for nullable parameter types. Variables, ordinary calls,
collection/struct construction, and defaults on `out` parameters are rejected.
An empty defaults vector clears all defaults; a failed update leaves them unchanged.
The setter is implemented by the frontend library; normal `NeoCore::Runtime`
embedding already links it.

`Audio.Play("hit")` is compiled as `Audio.Play("hit", 1.0, false)`. The callback
always receives three arguments; neither the callback nor the VM fills omissions.
Defaults are evaluated at registration and again during compilation, with cached
values shared by calls in that compilation. Host-to-script calls and function-value
callbacks retain exact arity. Changing defaults requires recompiling callers;
image loading rejects mismatched host default metadata. Schema JSON includes
defaults, so `--host`, `--check`, `--lsp` and `--host-impl` share the declarations.
Mock implementations still declare the complete method signature.

The C ABI exposes `NcSchemaMethodDefaults` with UTF-8 expression pointers and byte
lengths. In Unity, call `options.MethodDefaults(owner, "Play", "1.0", "false")`
after `options.Method(...)`; the callback still reads every parameter normally.
