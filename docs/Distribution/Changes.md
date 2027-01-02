# Runtime changes

## Scalar math calls and zero divisors

**Behavior change** — `math.fmod(x, 0.0)` and `math.fmod(x, -0.0)` now return
NaN in the interpreter and JIT. Earlier versions returned zero. Use
`y == 0.0 ? 0.0 : math.fmod(x, y)` to keep the previous behavior.
This also affects existing compiled images. No recompilation is required.

The JIT can call more scalar math functions directly, including `exp`,
`pow`, `Clamp`, `Lerp` and `MoveToward`. Short expressions such as
`math.sqrt(x*x + y*y)` can supply their arguments in registers.
Longer expressions use the ordinary call path. The JIT setting is unchanged.

## List length, insertion and removal

The interpreter and JIT skip the native call frame for `list.len()`,
`list.append(value)`, `list.append(value, index)` and `list.pop()` across
all element types. The methods still handle growth, struct values and ownership
of returned elements. Invalid insertion positions and empty pops still
raise runtime errors. Existing images benefit without recompilation.

## Swapping and removing list rows

Use `items.swap(i, j)` to exchange two valid positions in place without
copying struct values. See the [list example](Examples/list_swap.nc).
The compiler also avoids an extra struct copy when receiving the result
of `pop`, `remove`, `remove_swap`, `system.jsonDecode` or
`system.jsonDecodeLenient`.

Recompile scripts to benefit in the interpreter and JIT. Existing images
remain compatible. Images that call `list.swap` require a runtime with the
new method.

## Reading struct rows

Indexed list reads into local structs and more `foreach` loops can avoid
allocating a record for each row. A call that edits the source list still
leaves previously read values intact. See the [row example](Examples/rows.nc).

Recompile scripts to use this optimization in the interpreter and JIT.
Existing images remain compatible. Debug compilation keeps full local
structs for inspection.

## Read-only struct arguments

A direct call such as `IsAlive(unit)` can now avoid copying a local struct
when the compiler has verified that the function only reads the parameter.
No annotations are needed. Arguments still have value semantics. In
`Read(unit, unit.hp = 7)`, the first argument keeps the previous health.

Recompile scripts to benefit. Previously compiled images remain compatible.

## Struct results from script functions

A script call such as `Cell current = Read(i);` now transfers the returned
struct directly to `current`. This also applies to lambdas and calls through
function values. A later `Cell saved = current;` still copies the struct.
Changing a nested struct in one copy leaves the other unchanged. Collection
fields continue to share their contents.

Recompile scripts to benefit from this optimization. Existing images remain
compatible and keep the copy instructions they were compiled with.

## Map lookups

The interpreter and JIT now use a direct lookup for `map.contains` and
`map.try_get` with integer and string keys. For an optional value, use
`if (scores.try_get(key, out score))` with an existing variable. A missing
key leaves `score` unchanged. A stored null is a successful lookup.
Existing scripts and compiled images need no changes.

## Cycle collection with deferred destruction

When deferred destruction and cycle scans alternate, the VM now counts
arrivals from both frames when sizing the next cycle batch. This reduces
the number of unreachable cycles retained when a game drops ordinary
containers every frame. The traversal work limit still applies.

Deferred destruction remains off by default. Hosts that enable it can keep
calling `CollectGarbageForFrame()` or `CollectGarbage()` once per frame.

## WebAssembly runtime compatibility

Emscripten builds can use `system.date` and `system.utc_date` without
`wcsftime`. The 79-byte UTF-8 limit and UTC zone formatting are unchanged.
CMake enables C++ exceptions and optimizes the JSON reader in Debug builds.

Without pthreads, `jobs.open` reports the missing thread support when
selecting the default executor. `AsyncRequest.get` and `post` reject transfers
before retaining callbacks. A timeout of zero still expires immediately.
The Unity package does not include a WebGL player plug-in.

## Repeated string concatenation

Recompile scripts to use the improved handling of `s = s .. ...` in the
interpreter and JIT. A separator branch, a list or map lookup, a computed
suffix or a function result no longer forces a copy of the growing string
on every iteration. A call can still change a global while the right side
runs. The concatenation uses the value read before the call. Other owners
keep their original text. Existing compiled images remain readable.

## Unity callback errors

The Unity bridge now reports a fallback error when a managed exception's
`Message` is null or throws. Module loads fail with a compile diagnostic,
HTTP requests deliver a failed result to the script, and host methods,
property accessors and event registrations report a script error.
This keeps the HTTP worker available and lets the bridge release callback
references after a failed compilation. The native ABI is unchanged.

## Object resolver required for native types

Hosts that register even one native object type now need an
[object resolver](Runtime.md#native-object-types) before runtime creation,
compilation or image loading. This includes hosts that only pass object IDs.
The check prevents a later `is` or `as` expression from calling a missing
resolver. Schema export and hosts with only value types are unaffected.

## Entry file names during module loading

C++ hosts can grow the file cache in `CompileOptions::moduleLoader` even when
the cache holds the entry script. `Compile` and `Runtime::Prepare` retain the
original entry name for diagnostics and loader exceptions. `CompileImage`
stores that same name in [regular and debug images](Runtime.md#loading-compiled-images).

## Host schema export

C++ host schemas now reject inherited member conflicts during validation
and export even when the child member was registered first. This prevents
an export from replacing a working file with an unreadable schema or
silently dropping an event. Parent and child events with different names
can still share a registration method such as `On`.

If memory runs out while encoding a host schema, `HostSchemaDocument::SaveFile`
reports failure and preserves the existing file. Previously an export could
report success with missing method parameters or parameter names.

## Vector array transfers

C++ hosts can copy `array<Vector2>` and `array<Vector4>` slices using their
matching [vector buffers](Runtime.md#vector-buffers-in-c-hosts). Using a
Vector4 buffer with `array<Quaternion>` now throws `std::invalid_argument`.
Migrate those calls to `At` and `Set` in wxyz order. The compiler now emits separate
constructors and array operations for Vector4 and Quaternion.
Recompile all cached images from source for bytecode `0189`, even if the
scripts never use quaternions. The container version remains 7.

## Collecting cycles under memory pressure

The runtime can reclaim small independent cycles even when the traversal
buffer cannot grow. It retries smaller groups, keeps a small buffer in each
VM and returns empty pool pages without allocating more memory. Ordinary
collection keeps its work budget. After 16 successful batches, the collector
tries the normal group size again. Even when the sixteenth batch spans two
frames, the frame that finishes it can reclaim additional cycles within its
remaining root and work limits. Forced collection also makes fewer repeated
visits to live objects after memory becomes available.

When a batch must shrink, the collector retries its oldest candidates first.
This prevents recurring candidates from indefinitely delaying small cycles
during frame collection. A root that still needs more memory on its own
moves to the back of its queue.

If a single graph still needs more space, C++ collection calls can throw
`std::bad_alloc`. Release host memory before retrying. No script or API
changes are required.

## Coroutine collection in shared runtimes

Ordinary garbage collection now checks each coroutine against its owning instance.
This avoids scanning every idle instance for each coroutine graph in a frame.
Forced collection still checks all instances together. Scripts and hosts need no changes.

## Cleanup after nested script errors

The interpreter and JIT now release a failed call's local values before invoking the host error logger. If that logger calls the same instance and the second call also fails, the host still receives the original error once.

When a host method calls a script that runs out of memory, the runtime releases the nested call's arguments and closure along with its stack values. The host can reset the instance as before. No script or host changes are required.

## Cycle collection between frames

Fixed a leak when a script creates a cycle after the collector has visited an object and then drops its last external reference between collection steps. The collector can now revisit that object on a later pass. This also covers objects the collector has not reached yet, including cycles whose link to a global is removed between steps, for example by clearing a global list. Previously, even a forced collection could not free them. The fix applies to interpreter and JIT runtimes. Existing scripts and hosts need no changes.

## Debug compilation on JIT runtimes

On a JIT runtime, `Runtime::Prepare` and `Runtime::Compile` reject
`debug = true` before resolving imports or compiling source. Both return
a null program and report `JIT does not support debugging`. The runtime
can still run programs with debugging disabled. Use an interpreter
runtime to debug scripts.

## JIT preparation timing

The console now reports `prepare_ms` in `--stats`. Native hosts can read `JitStats::prepareNanoseconds`. The initial successful preparation is recorded per program. The console still defaults to JIT off. See [usage](Runtime.md).
